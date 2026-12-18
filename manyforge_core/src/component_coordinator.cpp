#include <algorithm>
#include <chrono>
#include <manyforge_core/component_coordinator.hpp>
#include <pthread.h>
#include <type_traits>

namespace manyforge::core {
namespace {

/// `action` as the member enum of an error arm (every arm names the same values).
template <typename Member>
Member action_member(const ComponentAction action) noexcept {
  switch (action) {
    case ComponentAction::kPrepare: return Member::prepare;
    case ComponentAction::kEnable: return Member::enable;
    case ComponentAction::kDisable: return Member::disable;
    case ComponentAction::kRecover: return Member::recover;
    case ComponentAction::kResetPosition: return Member::reset_position;
    case ComponentAction::kPowerOff: return Member::power_off;
    case ComponentAction::kReboot: return Member::reboot;
    case ComponentAction::kSimReset: return Member::sim_reset;
    case ComponentAction::kStartHandEyeCalibration: return Member::start_handeye_calibration;
    case ComponentAction::kEndHandEyeCalibration: return Member::end_handeye_calibration;
  }
  return Member::prepare;
}

/// A refused component action: `code` with the component and the action in
/// `Arm` (the code's arm), plus any members already set in `details`.
template <typename Arm>
ErrorDTO action_error(const std::string_view code, const std::string& component_id,
                      const ComponentAction action, Arm details = {}) {
  details.component_id = component_id;
  details.action = action_member<std::remove_cvref_t<decltype(details.action.value())>>(action);
  return MakeError(code, std::move(details));
}

/// A refusal whose arm carries only the component.
ErrorDTO component_error(const std::string_view code, const std::string& component_id) {
  link::ErrorDetailsComponentReferenceT details;
  details.component_id = component_id;
  return MakeError(code, std::move(details));
}

/// The same with a reason.
template <typename Arm>
ErrorDTO action_error(const std::string_view code, const ErrorReason reason,
                      const std::string& component_id, const ComponentAction action) {
  auto error = action_error<Arm>(code, component_id, action);
  error.reason = reason;
  return error;
}

// The arms of the codes refused here (error_details.yaml).
using NotReadyArm = link::ErrorDetailsComponentActionT;  // component_not_ready, component_action_in_progress
// component_action_refused, component_recovery_confirmation_changed
using RefusedArm = link::ErrorDetailsComponentActionT;
using UnsupportedArm = link::ErrorDetailsComponentActionT;
using OwnerNotPreparedArm = link::ErrorDetailsOwnerStateT;
using OwnerEstopArm = link::ErrorDetailsOwnerStateT;
using StaleArm = link::ErrorDetailsStateMismatchT;

/// A failed action's error: its code only.
ActionError action_failure(std::string code) {
  return ActionError{std::move(code), std::nullopt, std::nullopt, std::nullopt, std::nullopt};
}

/// The four lifecycle actions are always offered; the others only when the
/// adapter declares the matching capability.
bool action_supported(const ComponentAction action, const std::vector<Capability>& capabilities) {
  const auto declared = [&](const Capability capability) {
    return std::find(capabilities.begin(), capabilities.end(), capability) != capabilities.end();
  };
  switch (action) {
    case ComponentAction::kPrepare:
    case ComponentAction::kEnable:
    case ComponentAction::kDisable:
    case ComponentAction::kRecover:
      return true;
    case ComponentAction::kResetPosition:
      return declared(Capability::kResetPosition);
    case ComponentAction::kPowerOff:
      return declared(Capability::kPowerOff);
    case ComponentAction::kReboot:
      return declared(Capability::kReboot);
    case ComponentAction::kSimReset:
      return declared(Capability::kSimReset);
    case ComponentAction::kStartHandEyeCalibration:
      return declared(Capability::kStartHandEyeCalibration);
    case ComponentAction::kEndHandEyeCalibration:
      return declared(Capability::kEndHandEyeCalibration);
  }
  return false;
}

/// Whether `lifecycle` shows the result of a succeeded
/// `action`. Actions without a lifecycle target always do.
bool result_observed(const ComponentAction action, const ComponentState& state) {
  const auto lifecycle = state.lifecycle;
  switch (action) {
    case ComponentAction::kPrepare:
    case ComponentAction::kReboot:
      return lifecycle == ComponentLifecycle::kPrepared || lifecycle == ComponentLifecycle::kEnabled;
    case ComponentAction::kRecover:
      return !state.stop && (!state.reason || state.reason->code != kPartialActivationReason) &&
             lifecycle != ComponentLifecycle::kFault &&
             lifecycle != ComponentLifecycle::kOffline;
    case ComponentAction::kEnable:
      return lifecycle == ComponentLifecycle::kEnabled;
    case ComponentAction::kDisable:
      return lifecycle == ComponentLifecycle::kPrepared;
    case ComponentAction::kPowerOff:
      return lifecycle == ComponentLifecycle::kOffline;
    case ComponentAction::kResetPosition:
    case ComponentAction::kSimReset:
    case ComponentAction::kStartHandEyeCalibration:
    case ComponentAction::kEndHandEyeCalibration:
      return true;
  }
  return true;
}

/// Publication compares states without their clock-driven fields.
ComponentState without_ages(ComponentState state) {
  state.observed_at_ns = 0;
  for (auto& stream : state.streams) stream.age_ns.reset();
  return state;
}

/// The UTC clock, read next to the coordinator's clock (memory only).
std::int64_t utc_now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

/// Stamps the UTC time of a fault's and a stop's `since_ns`: kept from
/// `previous` (the published state) while it shows the same condition (code
/// and `since_ns`); otherwise the UTC clock read with `now`, back by the
/// condition's age.
void stamp_since_utc(ComponentState& state, const ComponentState* previous, const TimePoint now,
                     const std::int64_t utc_now) {
  const auto utc_of = [&](const std::int64_t since_ns) {
    return std::max<std::int64_t>(utc_now - (now - since_ns), 0);
  };
  if (state.fault) {
    const Fault* before = previous && previous->fault ? previous->fault.get() : nullptr;
    const auto stamped_utc =
        before && before->code == state.fault->code && before->since_ns == state.fault->since_ns
            ? before->since_utc_ns
            : utc_of(state.fault->since_ns);
    if (state.fault->since_utc_ns != stamped_utc) {
      auto updated = *state.fault;
      updated.since_utc_ns = stamped_utc;
      state.fault = std::make_shared<const Fault>(std::move(updated));
    }
  }
  if (state.stop) {
    const ComponentStop* before = previous && previous->stop ? &*previous->stop : nullptr;
    state.stop->since_utc_ns =
        before && before->code == state.stop->code && before->since_ns == state.stop->since_ns
            ? before->since_utc_ns
            : utc_of(state.stop->since_ns);
  }
}

bool same_states(const std::vector<ComponentState>& left, const std::vector<ComponentState>& right) {
  return std::equal(left.begin(), left.end(), right.begin(), right.end(),
                    [](const auto& a, const auto& b) { return without_ages(a) == without_ages(b); });
}

}  // namespace

ComponentLifecycle MapComponentLifecycleState(const ComponentLifecycleStateDTO state,
                                              const bool reachable) noexcept {
  switch (state) {
    case ComponentLifecycleStateDTO::kUndeclared:
    case ComponentLifecycleStateDTO::kDeclared:
      return reachable ? ComponentLifecycle::kNotPrepared : ComponentLifecycle::kOffline;
    case ComponentLifecycleStateDTO::kPrepared:
    case ComponentLifecycleStateDTO::kDisabling:
    case ComponentLifecycleStateDTO::kDisabled:
      return ComponentLifecycle::kPrepared;
    case ComponentLifecycleStateDTO::kActive:
      return ComponentLifecycle::kEnabled;
    case ComponentLifecycleStateDTO::kDegraded:
    case ComponentLifecycleStateDTO::kFaulted:
      return ComponentLifecycle::kFault;
  }
  return ComponentLifecycle::kFault;
}

ComponentCoordinator::ComponentCoordinator(IClock& clock, ComponentStatesSink publish)
    : clock_(clock), publish_(std::move(publish)) {}

ComponentCoordinator::ActionCompletion::~ActionCompletion() {
  std::lock_guard lock(coordinator->mutex_);
  --coordinator->actions_in_flight_;
  // The waiter cannot return until this guard has unlocked; after unlocking
  // this worker does not access the coordinator again.
  coordinator->actions_drained_.notify_all();
}

bool ComponentCoordinator::CloseAndDrainActions(
    std::chrono::steady_clock::time_point deadline) {
  std::unique_lock lock(mutex_);
  action_admission_closed_ = true;
  return actions_drained_.wait_until(lock, deadline,
                                     [this] { return actions_in_flight_ == 0; });
}

ComponentCoordinator::~ComponentCoordinator() {
  std::vector<std::jthread> workers;
  {
    std::lock_guard lock(mutex_);
    closing_ = true;
    for (auto& entry : entries_) workers.push_back(std::move(entry.worker));
  }
  // Each jthread requests stop and joins on destruction.
}

std::vector<std::jthread> ComponentCoordinator::SetComponents(
    std::vector<CoordinatedComponent> components) {
  std::vector<std::jthread> removed;
  {
    std::lock_guard lock(mutex_);
    std::vector<Entry> next;
    next.reserve(components.size());
    for (auto& component : components) {
      const auto current =
          std::find_if(entries_.begin(), entries_.end(), [&](const Entry& entry) {
            return entry.component_id == component.component_id &&
                   entry.adapter == component.adapter;
          });
      if (current != entries_.end()) {
        current->owner_id = std::move(component.owner_id);
        current->role = std::move(component.role);
        current->owner = component.owner;
        next.push_back(std::move(*current));
        entries_.erase(current);
      } else {
        // Apply may replace the adapter while its component reservation is
        // held; carry the existing reservation to the new entry by identity.
        const auto prior = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& entry) {
          return entry.component_id == component.component_id;
        });
        const bool reserved = prior != entries_.end() && prior->composite_reserved;
        next.push_back(Entry{std::move(component.component_id), std::move(component.adapter),
                             std::move(component.owner_id), std::move(component.role),
                             component.owner, std::nullopt, std::nullopt, false, false, {}, reserved});
      }
    }
    for (auto& entry : entries_) removed.push_back(std::move(entry.worker));
    entries_ = std::move(next);
  }
  // The removed actions' stop callbacks run after the lock.
  for (auto& worker : removed) worker.request_stop();
  // The host's reconciliation lane publishes the change on its next pass
  // (OD-499 (57) F11; OD-510 (1)).
  NotifyComponentChange();
  return removed;
}

ComponentRecoveryFact RecoveryFact(const ComponentState& state) {
  ComponentRecoveryFact result{state.component_id, std::nullopt, std::nullopt, "ready"};
  if (state.fault) {
    result.cause_code = std::string(to_string(state.fault->code));
    result.vendor_code = state.fault->vendor_code;
  } else if (state.stop) {
    result.cause_code = std::string(to_string(state.stop->code));
    result.vendor_code = state.stop->vendor_code;
  }
  if (state.stop) {
    result.stop_code = std::string(to_string(state.stop->code));
    result.stop_vendor_code = state.stop->vendor_code;
  }
  if (std::find(state.capabilities.begin(), state.capabilities.end(), Capability::kSimReset) !=
      state.capabilities.end()) result.eligibility = "excluded";
  else if (state.action) result.eligibility = "blocked";
  else if (state.fault && state.stop)
    result.eligibility = state.fault->code != FaultCode::kOwnerStalled && state.fault->clearable &&
                                 state.fault->operator_action == FaultOperatorAction::kRecover
                             ? "recover" : "blocked";
  else if (state.fault) {
    result.eligibility = state.fault->code == FaultCode::kOwnerStalled || !state.fault->clearable ? "blocked" :
        state.fault->operator_action == FaultOperatorAction::kRecover ? "recover" :
        state.fault->operator_action == FaultOperatorAction::kEnable ? "ready" : "blocked";
  } else if (state.stop) result.eligibility = "recover";
  else if (state.lifecycle == ComponentLifecycle::kOffline ||
           state.lifecycle == ComponentLifecycle::kNotPrepared ||
           state.lifecycle == ComponentLifecycle::kFault) result.eligibility = "unknown";
  return result;
}

Result<ComponentRecoveryPreflight> ComponentCoordinator::RecoveryPreflight(
    const std::string& component_id) const {
  using Reply = Result<ComponentRecoveryPreflight>;
  // The coordinator's part is copied under the lock; the adapters are read
  // after it (an observation without admission authority).
  struct Row {
    std::string component_id;
    std::optional<std::string> owner_id;
    std::optional<std::string> role;
    std::optional<ComponentActionInProgress> action;
    std::optional<ActionResult> last_action;
    std::shared_ptr<IComponentAdapter> adapter;
  };
  const auto copy = [](const Entry& row) {
    return Row{row.component_id, row.owner_id, row.role, row.action, row.last_action, row.adapter};
  };
  std::optional<Row> member;
  std::optional<Row> owner;
  {
    std::lock_guard lock(mutex_);
    const auto entry = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
      return row.component_id == component_id;
    });
    if (entry == entries_.end() || closing_)
      return Reply::Err(component_error("component_not_found", component_id));
    member = copy(*entry);
    if (entry->owner_id) {
      const auto found = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
        return row.component_id == *entry->owner_id;
      });
      if (found == entries_.end())
        return Reply::Err(action_error<OwnerNotPreparedArm>("owner_not_prepared", component_id, ComponentAction::kEnable));
      owner = copy(*found);
    }
  }
  const auto now = clock_.now();
  const auto utc_now = utc_now_ns();
  const auto read = [&](const Row& row) {
    auto state = row.adapter->State(now);
    stamp_since_utc(state, nullptr, now, utc_now);
    state.component_id = row.component_id;
    state.owner_id = row.owner_id;
    state.role = row.role;
    state.action = row.action;
    state.last_action = row.last_action;
    if (!(state.fault && state.fault->code == FaultCode::kOwnerStalled))
      state.capabilities = row.adapter->capabilities();
    return state;
  };
  ComponentRecoveryPreflight result{read(*member), std::nullopt};
  if (owner) result.owner = read(*owner);
  return Reply::Ok(std::move(result));
}

Result<ComponentActionInProgress> ComponentCoordinator::SubmitRecoveryEnable(
    const std::string& component_id, std::vector<ComponentRecoveryFact> confirmed,
    std::function<bool()> current, std::function<bool()> owner_recovered) {
  using Reply = Result<ComponentActionInProgress>;
  using Row = std::vector<Entry>::iterator;
  ComponentActionInProgress accepted{ComponentAction::kEnable, clock_.now()};
  // Every check on the coordinator's state, in today's order (all of them
  // rank before the facts); on none, `entry` and `owner` (end() for none) are
  // the rows. The caller holds `mutex_`.
  const auto state_refusal = [&](Row& entry, Row& owner) -> std::optional<ErrorDTO> {
    if (action_admission_closed_ || closing_) {
      return action_error<NotReadyArm>("component_not_ready", ErrorReason::coordinator_closing,
                                       component_id, ComponentAction::kEnable);
    }
    entry = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
      return row.component_id == component_id;
    });
    if (entry == entries_.end() || closing_)
      return component_error("component_not_found", component_id);
    if (entry->owner)
      return action_error<UnsupportedArm>("component_action_unsupported", component_id, ComponentAction::kEnable);
    if (entry->action || entry->composite_reserved)
      return action_error<NotReadyArm>("component_action_in_progress", component_id, ComponentAction::kEnable);
    owner = entries_.end();
    if (entry->owner_id) {
      owner = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
        return row.component_id == *entry->owner_id;
      });
      if (owner == entries_.end())
        return action_error<OwnerNotPreparedArm>("owner_not_prepared", component_id, ComponentAction::kEnable);
      if (owner->action || owner->composite_reserved)
        return action_error<NotReadyArm>("component_action_in_progress", component_id, ComponentAction::kEnable);
      const auto busy_member = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
        return row.owner_id == entry->owner_id && (row.action || row.composite_reserved);
      });
      if (busy_member != entries_.end())
        return action_error<NotReadyArm>("component_action_in_progress", component_id, ComponentAction::kEnable);
    }
    return std::nullopt;
  };
  const auto read_fact = [&](const std::string& id, const std::shared_ptr<IComponentAdapter>& source) {
    auto state = source->State(clock_.now());
    state.component_id = id;
    if (!(state.fault && state.fault->code == FaultCode::kOwnerStalled))
      state.capabilities = source->capabilities();
    return RecoveryFact(state);
  };
  // The adapters are read without the lock, between two memory-only passes
  // under it. Runs again only when the component list replaced the component
  // or its owner in between: the order "replaced, then Submit".
  for (;;) {
    std::shared_ptr<IComponentAdapter> adapter;
    std::optional<std::string> owner_id;
    std::shared_ptr<IComponentAdapter> owner_adapter;
    {
      std::lock_guard lock(mutex_);
      Row entry;
      Row owner;
      if (auto refused = state_refusal(entry, owner)) return Reply::Err(std::move(*refused));
      adapter = entry->adapter;
      owner_id = entry->owner_id;
      if (owner != entries_.end()) owner_adapter = owner->adapter;
    }
    std::vector<ComponentRecoveryFact> actual;
    if (owner_adapter) actual.push_back(read_fact(*owner_id, owner_adapter));
    actual.push_back(read_fact(component_id, adapter));
    std::optional<ErrorDTO> refused_by_facts;
    if (!current || !current()) {
      refused_by_facts = action_error<StaleArm>("stale_generation", component_id, ComponentAction::kEnable);
    } else if (actual != confirmed) {
      // OD-312: the causes changed, not the configuration: the GUI re-reads them.
      refused_by_facts = action_error<RefusedArm>("component_recovery_confirmation_changed", component_id, ComponentAction::kEnable);
    } else {
      const auto& member_fact = actual.back();
      const bool owner_recover = owner_adapter && actual.front().eligibility == "recover";
      if ((owner_adapter && actual.front().eligibility != "ready" && !owner_recover) ||
          member_fact.eligibility == "blocked" || member_fact.eligibility == "excluded" ||
          (member_fact.eligibility == "unknown" && !owner_recover))
        refused_by_facts = action_error<RefusedArm>("component_action_refused", component_id, ComponentAction::kEnable);
    }
    {
      std::lock_guard lock(mutex_);
      Row entry;
      Row owner;
      if (auto refused = state_refusal(entry, owner)) return Reply::Err(std::move(*refused));
      const auto current_owner =
          owner == entries_.end() ? std::shared_ptr<IComponentAdapter>{} : owner->adapter;
      if (entry->adapter != adapter || entry->owner_id != owner_id || current_owner != owner_adapter)
        continue;  // replaced since the read: read the current one
      if (refused_by_facts) return Reply::Err(std::move(*refused_by_facts));
      if (owner != entries_.end()) owner->composite_reserved = true;
      entry->action = accepted;
      entry->interrupted = false;
      ++actions_in_flight_;
    }
    // The thread is created without the lock and stored after it.
    std::jthread worker;
    try {
      auto action_body =
          [this, component_id, adapter, owner_id, owner_adapter,
           confirmed = std::move(confirmed), current = std::move(current),
           owner_recovered = std::move(owner_recovered),
           started = accepted.started_at_ns](std::stop_token stop) mutable {
            RunRecoveryEnable(component_id, adapter, owner_id, owner_adapter,
                              std::move(confirmed), std::move(current), std::move(owner_recovered), started, stop);
          };
      worker = std::jthread(
          [this, action_body = std::optional{std::move(action_body)}](std::stop_token stop) mutable {
            static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_comp_recover"));
            ActionCompletion completion{this};
            {
              auto action = std::move(*action_body);
              action_body.reset();
              action(stop);
            } // Both callable wrappers and captures retire before completion.
          });
    } catch (...) {
      // As today: the action is taken back and refused. No other request can
      // reserve the owner meanwhile, so its mark is this one's.
      {
        std::lock_guard lock(mutex_);
        for (auto& row : entries_) {
          if (row.component_id == component_id && row.adapter == adapter && row.action == accepted) {
            row.action.reset();
            row.interrupted = false;
          }
          if (owner_adapter && row.component_id == *owner_id) row.composite_reserved = false;
        }
        --actions_in_flight_;
        actions_drained_.notify_all();
      }
      return Reply::Err(action_error<RefusedArm>("component_action_refused", component_id, ComponentAction::kEnable));
    }
    // Joined without the lock.
    auto finished = StoreWorker(component_id, adapter, accepted, std::move(worker));
    // The host's reconciliation lane publishes the change on its next pass
    // (OD-499 (57) F11; OD-510 (1)).
    NotifyComponentChange();
    return Reply::Ok(accepted);
  }
}

std::jthread ComponentCoordinator::StoreWorker(const std::string& component_id,
                                               const std::shared_ptr<IComponentAdapter>& adapter,
                                               const ComponentActionInProgress& accepted,
                                               std::jthread worker) {
  std::stop_source stop(std::nostopstate);
  std::jthread finished;
  {
    std::lock_guard lock(mutex_);
    const auto entry = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
      return row.component_id == component_id && row.adapter == adapter;
    });
    if (entry != entries_.end() && !closing_ && entry->action == accepted) {
      // A Stop between the acceptance and here found no thread to stop.
      if (entry->interrupted || entry->handeye_end) stop = worker.get_stop_source();
      finished = std::move(entry->worker);
      entry->worker = std::move(worker);
    } else {
      // Replaced or removed (or closing) while the thread was being created:
      // its result is dropped, as for an action removed by SetComponents, and
      // it is joined by Submit. Or the action already ended (a short join).
      stop = worker.get_stop_source();
      finished = std::move(worker);
    }
  }
  stop.request_stop();
  return finished;
}

Result<ComponentActionInProgress> ComponentCoordinator::Submit(const std::string& component_id,
                                                                const ComponentAction action) {
  using Reply = Result<ComponentActionInProgress>;
  using Row = std::vector<Entry>::iterator;
  // The first checks on the coordinator's state, in today's order; on none,
  // `entry` is the component's row. The caller holds `mutex_`.
  const auto state_refusal = [&](Row& entry) -> std::optional<ErrorDTO> {
    if (action_admission_closed_ || closing_) {
      return action_error<NotReadyArm>("component_not_ready", ErrorReason::coordinator_closing,
                                       component_id, action);
    }
    entry = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
      return row.component_id == component_id;
    });
    if (entry == entries_.end())
      return component_error("component_not_found", component_id);
    const bool ends_start = action == ComponentAction::kEndHandEyeCalibration &&
                            entry->action && !entry->handeye_end &&
                            entry->action->action == ComponentAction::kStartHandEyeCalibration;
    if ((entry->action && !ends_start) || entry->composite_reserved)
      return action_error<NotReadyArm>("component_action_in_progress", component_id,
                          action);
    return std::nullopt;
  };
  const auto owner_row = [&](const std::optional<std::string>& owner_id) {
    return !owner_id ? entries_.end()
                     : std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
                         return row.component_id == *owner_id;
                       });
  };
  // An owner's power action disables its members first.
  const bool power_action = action == ComponentAction::kPowerOff || action == ComponentAction::kReboot;
  const bool motion_action =
      action == ComponentAction::kEnable || action == ComponentAction::kResetPosition;
  // The adapters are read without the lock, between two memory-only passes
  // under it. Runs again only when the component list replaced the component
  // or its owner in between: the order "replaced, then Submit".
  for (;;) {
    std::shared_ptr<IComponentAdapter> adapter;
    bool owner{};
    std::optional<std::string> owner_id;
    // The member's owner, when it is in the cell.
    std::shared_ptr<IComponentAdapter> owner_adapter;
    {
      std::lock_guard lock(mutex_);
      Row entry;
      if (auto refused = state_refusal(entry)) return Reply::Err(std::move(*refused));
      adapter = entry->adapter;
      owner = entry->owner;
      owner_id = entry->owner_id;
      if (const auto found = owner_row(owner_id); found != entries_.end())
        owner_adapter = found->adapter;
    }
    // The adapters' facts and the refusals they decide; returned under the
    // lock at today's positions.
    std::optional<ErrorDTO> refused_by_facts;
    // An owner offers no enable/disable.
    if (!action_supported(action, adapter->capabilities()) ||
        (owner && (action == ComponentAction::kEnable || action == ComponentAction::kDisable)))
      refused_by_facts = action_error<UnsupportedArm>("component_action_unsupported", component_id, action);
    if (!refused_by_facts && action == ComponentAction::kEnable) {
      auto state = adapter->State(clock_.now());
      state.capabilities = adapter->capabilities();
      if (RecoveryFact(state).eligibility != "excluded" && (state.fault || state.stop))
        refused_by_facts = action_error<RefusedArm>("component_action_refused", component_id, action);
    }
    // A position reset can't take effect while
    // the component's simulation isn't playing; refused at once, never waited.
    if (!refused_by_facts && action == ComponentAction::kResetPosition) {
      const auto reason = adapter->State(clock_.now()).reason;
      if (reason && reason->code == "simulation_not_playing")
        refused_by_facts = component_error("simulation_not_playing", component_id);
    }
    auto prepared_recovery = !refused_by_facts && action == ComponentAction::kRecover
                                 ? adapter->PrepareSharedOwnerRecovery()
                                 : IComponentAdapter::PreparedRecovery{};
    std::optional<ComponentState> owner_state;
    if (!refused_by_facts && owner_adapter) owner_state = owner_adapter->State(clock_.now());

    ComponentActionInProgress accepted;
    std::vector<GroupMember> members;
    {
      std::unique_lock lock(mutex_);
      Row entry;
      if (auto refused = state_refusal(entry)) return Reply::Err(std::move(*refused));
      const auto owner_entry = owner_row(owner_id);
      const auto current_owner =
          owner_entry == entries_.end() ? std::shared_ptr<IComponentAdapter>{} : owner_entry->adapter;
      if (entry->adapter != adapter || entry->owner != owner || entry->owner_id != owner_id ||
          current_owner != owner_adapter)
        continue;  // replaced since the read: read the current one
      if (refused_by_facts) return Reply::Err(std::move(*refused_by_facts));
      if (owner_id) {
        if (owner_entry != entries_.end() && owner_entry->composite_reserved)
          return Reply::Err(action_error<NotReadyArm>("component_action_in_progress", component_id, action));
        // An owner's stop (an e-stop and its latched error) is normal: it gates
        // motion (Enable, Reset position), never its members' Prepare, Disable
        // or Recover. Its explicit clear is the robot controller's Recover (Recover and
        // enable, or Enable all).
        if (owner_state && owner_state->lifecycle == ComponentLifecycle::kPrepared &&
            !owner_state->fault && owner_state->stop && motion_action && !prepared_recovery) {
          OwnerEstopArm details;
          details.owner_id = *owner_id;
          return Reply::Err(action_error("owner_estop_active", component_id, action, std::move(details)));
        }
        const bool owner_ready = owner_state &&
                                 owner_state->lifecycle == ComponentLifecycle::kPrepared &&
                                 !owner_state->fault;
        if (owner_entry == entries_.end() || (!owner_ready && !prepared_recovery)) {
          OwnerNotPreparedArm details;
          details.owner_id = *owner_id;
          return Reply::Err(action_error("owner_not_prepared", component_id, action, std::move(details)));
        }
      }
      const bool group = owner && power_action;
      if (owner && action == ComponentAction::kRecover) {
        const auto busy = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
          return row.owner_id == component_id && row.composite_reserved;
        });
        if (busy != entries_.end()) {
          NotReadyArm details;
          details.member_id = busy->component_id;
          return Reply::Err(
              action_error("component_action_in_progress", component_id, action, std::move(details)));
        }
      }
      if (group) {
        const auto busy = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
          return row.owner_id == component_id && (row.action || row.composite_reserved);
        });
        if (busy != entries_.end()) {
          NotReadyArm details;
          details.member_id = busy->component_id;
          return Reply::Err(
              action_error("component_action_in_progress", component_id, action, std::move(details)));
        }
      }
      accepted = ComponentActionInProgress{action, clock_.now()};
      if (entry->action) {
        // Only End during Start passes state_refusal here. If the Start
        // thread is still being installed, StoreWorker delivers the stop.
        entry->handeye_end = accepted;
        auto stop = entry->worker.get_stop_source();
        lock.unlock();
        stop.request_stop();
        NotifyComponentChange();
        return Reply::Ok(accepted);
      }
      if (group) {
        for (auto& row : entries_) {
          if (row.owner_id != component_id) continue;
          row.action = ComponentActionInProgress{ComponentAction::kDisable, accepted.started_at_ns};
          row.interrupted = false;
          members.push_back({row.component_id, row.adapter});
        }
      }
      entry->action = accepted;
      entry->interrupted = false;
      ++actions_in_flight_;
    }
    // The thread is created without the lock and stored after it.
    std::jthread worker;
    try {
      auto action_body =
        [this, component_id, adapter, action,
         started_at_ns = accepted.started_at_ns,
         members = std::move(members),
         prepared_recovery = std::move(prepared_recovery)](const std::stop_token& stop) {
          RunAction(component_id, adapter, action, started_at_ns, members, stop, prepared_recovery);
        };
      worker = std::jthread(
        [this, action_body = std::optional{std::move(action_body)}](const std::stop_token& stop) mutable {
          static_cast<void>(::pthread_setname_np(::pthread_self(), "mf_comp_action"));
          ActionCompletion completion{this};
          {
            auto run = std::move(*action_body);
            action_body.reset();
            run(stop);
          } // Both callable wrappers and captures retire before completion.
        });
    } catch (...) {
      {
        std::lock_guard lock(mutex_);
        --actions_in_flight_;
        actions_drained_.notify_all();
      }
      throw;
    }
    // Joined without the lock.
    auto finished = StoreWorker(component_id, adapter, accepted, std::move(worker));
    // The host's reconciliation lane publishes the change on its next pass
    // (OD-499 (57) F11; OD-510 (1)).
    NotifyComponentChange();
    return Reply::Ok(accepted);
  }
}

void ComponentCoordinator::RunRecoveryEnable(
    const std::string& component_id, const std::shared_ptr<IComponentAdapter>& adapter,
    const std::optional<std::string>& owner_id, const std::shared_ptr<IComponentAdapter>& owner,
    std::vector<ComponentRecoveryFact> confirmed, std::function<bool()> current,
    std::function<bool()> owner_recovered,
    const std::int64_t started_at_ns, const std::stop_token stop) {
  ActionResult result;
  result.action = ComponentAction::kEnable;
  result.started_at_ns = started_at_ns;
  result.outcome = ActionOutcome::kFailed;
  const auto refused = [&](std::string code) { result.error = action_failure(std::move(code)); };
  auto member_fact = confirmed.back();
  std::optional<ComponentRecoveryFact> owner_fact;
  if (owner) owner_fact = confirmed.front();
  const auto read = [&](const std::string& id, const std::shared_ptr<IComponentAdapter>& source) {
    auto state = source->State(clock_.now());
    state.component_id = id;
    if (!(state.fault && state.fault->code == FaultCode::kOwnerStalled))
      state.capabilities = source->capabilities();
    return RecoveryFact(state);
  };
  // The adapters' facts are read before the lock; under it only the identity
  // of the member and its owner and their reservations.
  const auto revalidate = [&] {
    if (stop.stop_requested() || !current()) return false;
    if (owner && read(*owner_id, owner) != *owner_fact) return false;
    if (read(component_id, adapter) != member_fact) return false;
    std::lock_guard lock(mutex_);
    const auto member = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
      return row.component_id == component_id && row.adapter == adapter && row.owner_id == owner_id;
    });
    if (member == entries_.end() || !member->action) return false;
    if (!owner) return true;
    return std::any_of(entries_.begin(), entries_.end(), [&](const Entry& row) {
      return owner_id && row.component_id == *owner_id && row.adapter == owner && row.composite_reserved;
    });
  };
  const auto phase = [&](const std::string& id, const std::shared_ptr<IComponentAdapter>& target,
                         ComponentAction action) {
    ActionResult step;
    step.action = action;
    step.outcome = ActionOutcome::kFailed;
    try {
      auto prepared = !stop.stop_requested() && action == ComponentAction::kRecover
                          ? target->PrepareSharedOwnerRecovery() : IComponentAdapter::PreparedRecovery{};
      if (stop.stop_requested()) {
        step.error = action_failure("component_action_interrupted_by_stop");
      } else if (prepared && !revalidate()) {
        step.error = action_failure("stale_generation");
      } else {
        step = prepared ? prepared(stop) : target->RunConfirmed(action, stop, revalidate);
        if (step.outcome == ActionOutcome::kSucceeded &&
            !result_observed(action, target->State(clock_.now()))) {
          step.outcome = ActionOutcome::kFailed;
          step.error = action_failure("component_action_result_not_observed");
        }
      }
    } catch (...) {
      step.outcome = ActionOutcome::kUnknown;
      step.error = action_failure("component_action_outcome_unknown");
    }
    result.phases.push_back({id, action, step.outcome, step.error});
    if (step.outcome != ActionOutcome::kSucceeded) {
      result.outcome = step.outcome;
      result.error = step.error;
      return false;
    }
    return true;
  };
  try {
    bool proceed = true;
    if (owner && owner_fact->eligibility == "recover") {
      proceed = phase(*owner_id, owner, ComponentAction::kRecover);
      if (proceed && owner_recovered && !owner_recovered()) {
        refused("stale_generation");
        proceed = false;
      }
      if (proceed) {
        owner_fact = ComponentRecoveryFact{*owner_id, std::nullopt, std::nullopt, "ready"};
        const auto observed = read(component_id, adapter);
        if (observed.eligibility == "ready" && !observed.cause_code && !observed.stop_code) {
          member_fact = observed;
        } else if (observed != member_fact || member_fact.eligibility == "unknown") {
          refused("component_recovery_confirmation_changed");
          proceed = false;
        }
      }
    }
    if (proceed && member_fact.eligibility == "recover") {
      proceed = phase(component_id, adapter, ComponentAction::kRecover);
      if (proceed) member_fact = ComponentRecoveryFact{component_id, std::nullopt, std::nullopt, "ready"};
    }
    if (proceed && phase(component_id, adapter, ComponentAction::kEnable)) {
      result.outcome = ActionOutcome::kSucceeded;
      result.error.reset();
    }
  } catch (...) {
    result.outcome = ActionOutcome::kUnknown;
    refused("component_action_outcome_unknown");
  }
  {
    std::lock_guard lock(mutex_);
    if (owner_id) {
      const auto parent = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
        return row.component_id == *owner_id && row.adapter == owner;
      });
      if (parent != entries_.end()) parent->composite_reserved = false;
    }
  }
  result.finished_at_ns = clock_.now();
  Finish(component_id, adapter, std::move(result));
}

void ComponentCoordinator::RunAction(const std::string& component_id,
                                     const std::shared_ptr<IComponentAdapter>& adapter,
                                     const ComponentAction action, const std::int64_t started_at_ns,
                                     const std::vector<GroupMember>& members,
                                     const std::stop_token& stop,
                                     const IComponentAdapter::PreparedRecovery& prepared_recovery) {
  // A succeeded action whose adapter state doesn't show its
  // result is recorded failed.
  const auto stamped = [&](ActionResult result, const ComponentAction run,
                           const std::shared_ptr<IComponentAdapter>& runner) {
    if (result.outcome == ActionOutcome::kSucceeded &&
        !result_observed(run, runner->State(clock_.now()))) {
      result.outcome = ActionOutcome::kFailed;
      result.error = action_failure("component_action_result_not_observed");
    }
    result.action = run;
    result.started_at_ns = started_at_ns;
    result.finished_at_ns = clock_.now();
    return result;
  };
  std::optional<ActionResult> refused;
  for (const auto& member : members) {
    if (refused) {
      Finish(member.component_id, member.adapter, std::nullopt);
      continue;
    }
    auto disabled = stamped(member.adapter->Run(ComponentAction::kDisable, stop),
                            ComponentAction::kDisable, member.adapter);
    if (disabled.outcome != ActionOutcome::kSucceeded) refused = disabled;
    Finish(member.component_id, member.adapter, std::move(disabled));
  }
  Finish(component_id, adapter,
         stamped(refused ? std::move(*refused)
                         : prepared_recovery ? prepared_recovery(stop) : adapter->Run(action, stop),
                 action, adapter));
}

void ComponentCoordinator::Finish(const std::string& component_id,
                                  const std::shared_ptr<IComponentAdapter>& adapter,
                                  std::optional<ActionResult> result) {
  {
    std::unique_lock lock(mutex_);
    const auto current = [&] {
      return std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
        return row.component_id == component_id && row.adapter == adapter;
      });
    };
    auto entry = current();
    if (entry == entries_.end() || closing_) return;  // removed from the cell
    const bool stop_failed = result && result->error &&
                             result->error->code == "component_process_stop_failed" &&
                             (result->action == ComponentAction::kStartHandEyeCalibration ||
                              result->action == ComponentAction::kEndHandEyeCalibration);
    if (stop_failed && entry->handeye_end) {
      // The exact session failed to stop. Only Recover can try again.
      result->action = entry->handeye_end->action;
      result->started_at_ns = entry->handeye_end->started_at_ns;
      result->finished_at_ns = clock_.now();
      entry->handeye_end.reset();
    } else if (result && result->action == ComponentAction::kStartHandEyeCalibration &&
               (entry->handeye_end || (entry->interrupted && result->outcome == ActionOutcome::kSucceeded))) {
      // The stop may have raced readiness after the adapter's last check.
      // End on the same worker, never concurrently with Start. It is a
      // no-op after successful cleanup and respects a failed stop's latch.
      lock.unlock();
      auto ended = adapter->Run(ComponentAction::kEndHandEyeCalibration, {});
      lock.lock();
      entry = current();
      if (entry == entries_.end() || closing_) return;
      if (entry->handeye_end) {
        ended.action = ComponentAction::kEndHandEyeCalibration;
        ended.started_at_ns = entry->handeye_end->started_at_ns;
        entry->handeye_end.reset();
      } else {
        ended.action = result->action;
        ended.started_at_ns = result->started_at_ns;
        if (ended.outcome == ActionOutcome::kSucceeded) {
          ended.outcome = ActionOutcome::kFailed;
          ended.error = action_failure("component_action_interrupted_by_stop");
        }
      }
      ended.finished_at_ns = clock_.now();
      result = std::move(ended);
    } else if (result && entry->interrupted && result->outcome == ActionOutcome::kFailed &&
               !stop_failed) {
      auto vendor = result->error.value_or(ActionError{});
      result->error = ActionError{"component_action_interrupted_by_stop", std::nullopt,
                                  std::move(vendor.vendor_code), std::move(vendor.external_text),
                                  std::move(vendor.cause)};
    }
    entry->action.reset();
    entry->interrupted = false;
    if (result) entry->last_action = std::move(result);
  }
  // The host's reconciliation lane publishes the change on its next pass
  // (OD-499 (57) F11; OD-510 (1)).
  NotifyComponentChange();
}

void ComponentCoordinator::InterruptActions() {
  InterruptActionsOf([](std::string_view) { return true; });
}

std::optional<std::int64_t> ComponentCoordinator::Refresh() {
  struct Snapshot {
    std::string component_id;
    std::optional<std::string> owner_id;
    std::optional<std::string> role;
    std::optional<ComponentActionInProgress> action;
    std::optional<ActionResult> last_action;
    std::shared_ptr<IComponentAdapter> adapter;
    std::vector<Capability> last_published_capabilities;
    /// OD-452: set before this Refresh reads the adapter.
    bool forward{};
  };
  std::vector<Snapshot> snapshots;
  {
    std::lock_guard lock(mutex_);
    snapshots.reserve(entries_.size());
    for (const auto& entry : entries_) {
      const auto previous = std::find_if(published_.begin(), published_.end(),
          [&](const auto& state) { return state.component_id == entry.component_id; });
      snapshots.push_back({entry.component_id, entry.owner_id, entry.role,
                           entry.handeye_end ? entry.handeye_end : entry.action,
                           entry.last_action, entry.adapter,
                           previous == published_.end() ? std::vector<Capability>{}
                                                        : previous->capabilities,
                           entry.forward_next});
    }
  }
  const auto now = clock_.now();
  const auto utc_now = utc_now_ns();
  std::vector<ComponentState> states;
  states.reserve(snapshots.size());
  std::optional<std::int64_t> next_change;
  for (auto& snapshot : snapshots) {
    auto observed = snapshot.adapter->State(now);
    if (const auto at = snapshot.adapter->NextStateChangeAt(now); at && (!next_change || *at < *next_change))
      next_change = at;
    observed.component_id = std::move(snapshot.component_id);
    observed.owner_id = std::move(snapshot.owner_id);
    observed.role = std::move(snapshot.role);
    // A stall can be published between this State check and capabilities;
    // that Refresh may wait, and the next one will observe the latch.
    observed.capabilities = observed.fault && observed.fault->code == FaultCode::kOwnerStalled
                                ? std::move(snapshot.last_published_capabilities)
                                : snapshot.adapter->capabilities();
    observed.action = std::move(snapshot.action);
    observed.last_action = std::move(snapshot.last_action);
    states.push_back(std::move(observed));
  }
  // A member is usable only while its owner is. Owners
  // have no owner, so their states here are their adapters' own.
  const auto adapter_states = states;
  for (std::size_t index = 0; index < states.size(); ++index) {
    auto& state = states[index];
    if (!state.owner_id) continue;
    // A member's own stalled transport stays visible independently of the
    // (separately held) shared-owner Recover eligibility.
    if (state.lifecycle == ComponentLifecycle::kFault && state.fault &&
        state.fault->code == FaultCode::kOwnerStalled) continue;
    // Keep the actionable shared-owner fault visible while its Recover can
    // repair that owner; unrelated member states retain normal presentation.
    if (state.lifecycle == ComponentLifecycle::kFault && state.fault &&
        snapshots[index].adapter->CanRecoverSharedOwner()) continue;
    const auto owner = std::find_if(adapter_states.begin(), adapter_states.end(),
                                    [&](const auto& row) { return row.component_id == *state.owner_id; });
    if (owner != adapter_states.end()) state = presented_member_state(std::move(state), *owner);
  }
  {
    std::lock_guard lock(mutex_);
    if (closing_) return std::nullopt;
    // OD-311, OD-510 (1): a pass that read the component set SetComponents
    // has since replaced publishes nothing; a leaving component's adapter may
    // have been read while its process stopped. SetComponents raised the wake
    // after this pass's generation read, so the next pass runs at once with
    // the new set.
    if (!std::equal(snapshots.begin(), snapshots.end(), entries_.begin(), entries_.end(),
                    [](const Snapshot& snapshot, const Entry& entry) {
                      return snapshot.adapter == entry.adapter;
                    }))
      return std::nullopt;
    for (auto& state : states) {
      const auto previous = std::find_if(published_.begin(), published_.end(),
          [&](const auto& row) { return row.component_id == state.component_id; });
      stamp_since_utc(state, previous == published_.end() ? nullptr : &*previous, now, utc_now);
    }
    // OD-452: a component marked to forward is published even unchanged;
    // only the marks read before this Refresh's adapter reads are cleared
    // (a later mark waits for a read after it).
    const bool forward = std::any_of(snapshots.begin(), snapshots.end(),
                                     [](const Snapshot& snapshot) { return snapshot.forward; });
    if (!forward && same_states(states, published_)) return next_change;
    published_ = states;
    for (std::size_t index = 0; forward && index < snapshots.size(); ++index) {
      if (!snapshots[index].forward) continue;
      const auto entry = std::find_if(entries_.begin(), entries_.end(), [&](const auto& row) {
        return row.component_id == states[index].component_id;
      });
      if (entry != entries_.end()) entry->forward_next = false;
    }
  }
  publish_(states);
  return next_change;
}

std::optional<std::string> ComponentCoordinator::ReserveForApply(
    const std::vector<std::string>& component_ids, std::vector<std::string>& reserved) {
  reserved.clear();
  reserved.reserve(component_ids.size());
  std::lock_guard lock(mutex_);
  for (const auto& id : component_ids) {
    const auto entry = std::find_if(entries_.begin(), entries_.end(),
                                    [&](const Entry& row) { return row.component_id == id; });
    if (entry != entries_.end()) {
      if (entry->action || entry->composite_reserved) return id;
      if (entry->owner_id) {
        const auto owner = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& row) {
          return row.component_id == *entry->owner_id;
        });
        if (owner != entries_.end() && (owner->action || owner->composite_reserved)) return id;
      }
    }
  }
  for (const auto& entry : entries_)
    if (std::find(component_ids.begin(), component_ids.end(), entry.component_id) != component_ids.end())
      reserved.push_back(entry.component_id);
  for (auto& entry : entries_)
    if (std::find(reserved.begin(), reserved.end(), entry.component_id) != reserved.end())
      entry.composite_reserved = true;
  return std::nullopt;
}

void ComponentCoordinator::ReleaseApplyReservation(
    const std::vector<std::string>& component_ids) noexcept {
  std::lock_guard lock(mutex_);
  for (auto& entry : entries_)
    if (std::find(component_ids.begin(), component_ids.end(), entry.component_id) != component_ids.end())
      entry.composite_reserved = false;
}

std::vector<ComponentState> ComponentCoordinator::States() const {
  std::lock_guard lock(mutex_);
  return published_;
}

}  // namespace manyforge::core
