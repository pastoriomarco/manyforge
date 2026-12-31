#include "resource_addressed_execution_kernel_internal.hpp"

namespace manyforge::core {

// Cell latch. A latch condition is armed when a
// Stop is accepted, or when a component becomes unhealthy while anything
// executes. While armed, the cell is latched when a non-exempt component has
// a stop, is in `fault` or `offline`, or reports `activity: unknown` (a
// member shown offline through its owner is its owner's cause). The
// arm clears when every component in the cell is healthy and idle. A
// component offline by the operator's own power action, or a member offline
// through a not-prepared owner, is outside the latch (`latch_exempt`).
// Every change recomputes it and posts when it latches and when it clears to
// the journal writer (`refresh_cell_latch_locked`).
//
// A component whose last Stop ended uncontained (stop state model §3.6 F2)
// counts as `activity: unknown` with reason `stop_unconfirmed` until a state
// of it arriving after the failure reports idle; the existing latch then
// holds by itself (R1) and clears by itself (R2). No new latch exists.
//
// OD-379: a component that enters `fault` while an operation executes also
// stops every robot in motion, in the same locked step that arms the latch:
// one Kernel-internal `component_fault` Stop of the whole cell, each robot
// with its fault Stop profile (as the runtime monitor's containment). A
// component stop (e-stop) or `offline` only latches, and a simulation that
// is not playing is neither (`simulation_not_playing` is no fault).

void ResourceAddressedExecutionKernel::observe_component_states(
    std::vector<ComponentState> states) {
  // 2 = the two I/O services (`io_signal_service_` and `global_io_rule_service_`).
  std::array<std::shared_ptr<IIoSignalService>, 2U> resumed{};
  std::size_t resumed_count = 0U;
  bool journal_posted = false;
  {
    auto scratch = acquire_stop_scratch();
    auto& handoff = scratch.handoff();
    {
      std::lock_guard state_lock(state_mutex_);
      const bool was_latched = cell_latched_locked();
      const auto posted = journal_posted_count_.load(std::memory_order_relaxed);
      if (const auto fault = observe_component_states_locked(std::move(states)))
        request_component_fault_stop_locked(*fault, handoff);
      journal_posted = journal_posted_count_.load(std::memory_order_relaxed) != posted;
      // Interrupt evaluation resumes when the latch ends. A rule whose
      // condition became true meanwhile trips now (the level, not a lost edge),
      // without waiting for its next sample.
      if (was_latched && !cell_latched_locked()) {
        if (io_signal_service_) resumed[resumed_count++] = io_signal_service_;
        if (global_io_rule_service_ && global_io_rule_service_ != io_signal_service_)
          resumed[resumed_count++] = global_io_rule_service_;
      }
    }
    complete_stop_handoff(handoff);
  }
  if (journal_posted) wake_journal_writer();
  for (std::size_t index = 0U; index < resumed_count; ++index)
    (void)notify_io_rule_evidence_processing(resumed[index]);
}

std::optional<ResourceAddressedExecutionKernel::ComponentFaultCause>
ResourceAddressedExecutionKernel::observe_component_states_locked(
    std::vector<ComponentState> states) {
  bool arm = false;
  // OD-379: the first component that entered `fault` in this update while an
  // operation executes (once per fault episode of each component).
  std::optional<std::size_t> first_fault_index;
  if (execution_in_progress_locked()) {
    for (std::size_t index = 0U; index < states.size(); ++index) {
      const auto& state = states[index];
      if (component_healthy(state) || latch_exempt(state, states)) continue;
      const auto previous =
          std::find_if(component_states_.begin(), component_states_.end(),
                       [&](const auto& row) { return row.component_id == state.component_id; });
      if (previous == component_states_.end() || component_healthy(*previous)) arm = true;
      if (!first_fault_index && state.lifecycle == ComponentLifecycle::kFault &&
          (previous == component_states_.end() ||
           previous->lifecycle != ComponentLifecycle::kFault))
        first_fault_index = index;
    }
  }
  std::optional<ComponentFaultCause> fault_stop;
  // Only while an operation executes: a run between nodes has nothing to
  // stop (the latch refuses its next node).
  if (first_fault_index &&
      std::any_of(active_operations_.begin(), active_operations_.end(),
                  [](const auto& row) { return !terminal(row.second->state.state); })) {
    // Zero-allocation cause kept by each started participant (refcount
    // increment on `fault` and `stop_component_table_`; full `ErrorDTO` built
    // off the hot path when publishing/settling).
    const auto& first = states[*first_fault_index];
    ComponentFaultCause cause;
    cause.fault = first.fault;
    if (const auto table_index = stop_component_index_locked(first.component_id)) {
      cause.component_table = stop_component_table_;
      cause.component_index = *table_index;
    } else {
      // Non-controllable components (e.g. I/O banks such as "io.bank", sensors,
      // assistants) are outside `stop_component_scope_` / `stop_component_table_`.
      const auto copy_len =
          std::min(first.component_id.size(), cause.fallback_component_id.bytes.size());
      std::copy_n(first.component_id.data(), copy_len, cause.fallback_component_id.bytes.data());
      cause.fallback_component_id.length = static_cast<std::uint16_t>(copy_len);
    }
    fault_stop = std::move(cause);
  }
  // A component that becomes `prepared` starts its outputs'
  // core-held `changed_outside` signals false.
  if (io_signal_service_) {
    for (const auto& state : states) {
      if (state.lifecycle != ComponentLifecycle::kPrepared) continue;
      // The stopped-owner presentation shows members as Prepared/Disabled;
      // it is not a Prepare action and must not reset output change flags.
      if (state.owner_id && state.reason &&
          state.reason->code == kStoppedByEstopReason &&
          std::any_of(states.begin(), states.end(), [&](const auto& owner) {
            return owner.component_id == *state.owner_id && owner.stop.has_value();
          })) continue;
      const auto previous =
          std::find_if(component_states_.begin(), component_states_.end(),
                       [&](const auto& row) { return row.component_id == state.component_id; });
      if (previous != component_states_.end() &&
          previous->lifecycle == ComponentLifecycle::kPrepared)
        continue;
      (void)io_signal_service_->ClearComponentOutsideChanges(
          ControllableComponentId(state.component_id));
    }
  }
  component_states_ = std::move(states);
  // F2 clear: only the controller's own idle report clears "stop
  // unconfirmed" (Reset and Recover do not). Ordered by arrival under this
  // lock: the first idle state in a component-state update that arrives after
  // the failure was recorded clears it. Component states are stamped by the
  // host's component runtime clock (`WallClock`, roboplan
  // `ros_managed_runtime_host.cpp:7280`), not necessarily the Kernel's clock
  // (`clock_`, a FakeClock in tests), so no times are compared across clocks.
  if (stop_unconfirmed_.table) {
    for (const auto& state : component_states_) {
      if (state.activity != ComponentActivity::kIdle) continue;
      const auto index = stop_component_index_locked(state.component_id);
      if (index && stop_unconfirmed_.marked[*index]) stop_unconfirmed_.marked[*index] = 0U;
    }
  }
  refresh_cell_latch_locked(arm);
  return fault_stop;
}

void ResourceAddressedExecutionKernel::request_component_fault_stop_locked(
    const ComponentFaultCause& cause, StopHandoff& handoff) noexcept {
  // One Stop of the whole cell through the one Stop core: every executing
  // robot's participant starts its fault Stop profile; one already stopping
  // is covered, not restarted (its Stop keeps its own cause). Never refused.
  StopRequest request;
  request.request_key = mint_kernel_request_key();
  request.kind = StopKind::kComponentFault;
  request.selector = StopSelectorKind::kCell;
  request.source_label = "kernel.component_fault";
  request.reason = error_codes::kComponentFault;
  request.attribution_rank = StopAttribution{StopAttributionClass::kOperator, 0, 0U};
  request.mode = StopMode::kFault;
  const auto record = request_stop_locked(request, handoff);
  const StopEventId event_id = stop_events_.records[record].event_id;
  // The participants this event started keep the shared fault cause (refcount
  // increment, zero allocations); their Stop lanes materialize `terminal_error`
  // off the hot path when settling.
  for (auto& [id, operation] : active_operations_) {
    static_cast<void>(id);
    for (auto& participant : operation->participants) {
      if (participant.stop.started_by != event_id) continue;
      participant.component_fault_cause = cause;
      mark_recovery_assessment_locked(*operation);
    }
  }
}

ErrorDTO ResourceAddressedExecutionKernel::component_fault_error(
    const ComponentFaultCause& cause) {
  std::string component_id;
  if (cause.component_table && cause.component_index &&
      *cause.component_index < cause.component_table->size()) {
    component_id = (*cause.component_table)[*cause.component_index].value();
  } else {
    component_id = std::string(cause.fallback_component_id.view());
  }
  link::ErrorDetailsComponentFaultT facts;
  if (cause.fault && cause.fault->details.type == link::ErrorDetails::component_fault) {
    facts = *cause.fault->details.Ascomponent_fault();
  }
  facts.component_id = std::move(component_id);
  if (cause.fault) {
    // The generated enum lists FaultCode's wire names in FaultCode's order.
    using WireFaultCode = decltype(facts.fault_code)::value_type;
    static_assert(static_cast<int>(WireFaultCode::MAX) ==
                  static_cast<int>(FaultCode::kComponentOwnerFailed));
    facts.fault_code = static_cast<WireFaultCode>(cause.fault->code);
    facts.fault_reason = cause.fault->reason;
    // The controller's own code (e.g. xArm `C<n>`) next to its text, so the
    // operation's terminal error names what the controller reported.
    if (cause.fault->vendor_code) facts.vendor_code = *cause.fault->vendor_code;
  }
  ErrorDTO result =
      MakeError(error_codes::kComponentFault, ErrorReason::component_fault, std::move(facts));
  // The fault's controller or process text stays the outside text (C19).
  if (cause.fault && cause.fault->external_text)
    result.external_text = std::make_unique<ExternalText>(*cause.fault->external_text);
  // The typed error behind the fault (C18) stays this error's typed cause.
  if (cause.fault && cause.fault->cause)
    result.cause = std::make_unique<ErrorCause>(*cause.fault->cause);
  return result;
}

void ResourceAddressedExecutionKernel::set_stop_listener(IStopListener* listener) noexcept {
  stop_listener_.store(listener, std::memory_order_release);
}

void ResourceAddressedExecutionKernel::rebuild_stop_component_table_locked() {
  auto table = std::make_shared<StopComponentTable>();
  table->reserve(stop_component_scope_.size());
  for (const auto& component : stop_component_scope_)
    table->push_back(component.controllable_component_id);
  std::sort(table->begin(), table->end());
  table->erase(std::unique(table->begin(), table->end()), table->end());
  // Keep the marks of components that stay in the cell.
  std::vector<std::uint8_t> marked(table->size(), 0U);
  if (stop_unconfirmed_.table) {
    for (std::size_t old_index = 0U; old_index < stop_unconfirmed_.table->size(); ++old_index) {
      if (!stop_unconfirmed_.marked[old_index]) continue;
      const auto& id = (*stop_unconfirmed_.table)[old_index];
      const auto found = std::lower_bound(table->begin(), table->end(), id);
      if (found == table->end() || *found != id) continue;
      marked[static_cast<std::size_t>(found - table->begin())] = 1U;
    }
  }
  std::shared_ptr<const StopComponentTable> shared = std::move(table);
  stop_unconfirmed_.table = shared;
  stop_unconfirmed_.marked = std::move(marked);
  stop_component_count_.store(shared->size(), std::memory_order_release);
  stop_component_table_ = std::move(shared);
  grow_stop_scratch_component_words_locked(
      (stop_component_count_.load(std::memory_order_relaxed) + 63U) / 64U);
  // The cell's latch, which every retry eligibility reads, covers these components.
  mark_recovery_assessments_locked();
}

std::optional<std::size_t> ResourceAddressedExecutionKernel::stop_component_index_locked(
    const std::string_view component) const noexcept {
  if (!stop_component_table_) return std::nullopt;
  const auto& table = *stop_component_table_;
  const auto found = std::lower_bound(
      table.begin(), table.end(), component,
      [](const ControllableComponentId& row, const std::string_view id) {
        return row.value() < id;
      });
  if (found == table.end() || found->value() != component) return std::nullopt;
  return static_cast<std::size_t>(found - table.begin());
}

bool ResourceAddressedExecutionKernel::stop_unconfirmed_locked(
    const std::string_view component_id) const noexcept {
  if (!stop_unconfirmed_.table) return false;
  const auto& table = *stop_unconfirmed_.table;
  const auto found = std::lower_bound(
      table.begin(), table.end(), component_id,
      [](const ControllableComponentId& row, std::string_view id) { return row.value() < id; });
  return found != table.end() && found->value() == component_id &&
         stop_unconfirmed_.marked[static_cast<std::size_t>(found - table.begin())] != 0U;
}

std::vector<ComponentState> ResourceAddressedExecutionKernel::latch_component_states_locked() const {
  auto states = component_states_;
  for (auto& state : states) {
    if (!stop_unconfirmed_locked(state.component_id)) continue;
    state.activity = ComponentActivity::kUnknown;
    state.reason = ComponentStateReason{std::string(kStopUnconfirmedReason)};
  }
  return states;
}

std::vector<ControllableComponentId> ResourceAddressedExecutionKernel::stop_unconfirmed_components()
    const {
  std::lock_guard state_lock(state_mutex_);
  std::vector<ControllableComponentId> components;
  if (!stop_unconfirmed_.table) return components;
  for (std::size_t index = 0U; index < stop_unconfirmed_.table->size(); ++index)
    if (stop_unconfirmed_.marked[index]) components.push_back((*stop_unconfirmed_.table)[index]);
  return components;
}

std::vector<ErrorDTO> ResourceAddressedExecutionKernel::ReadExecutionBlocks() const {
  std::lock_guard state_lock(state_mutex_);
  std::vector<ErrorDTO> blocks;
  if (internal_fault_) {
    // The contained fault is the block's cause.
    auto block = MakeError("execution_host_internal_fault");
    SetCause(block, internal_fault_->error);
    blocks.push_back(std::move(block));
  }
  return blocks;
}

CellLatch ResourceAddressedExecutionKernel::get_cell_latch() const {
  std::lock_guard state_lock(state_mutex_);
  if (!cell_latch_armed_) return {};
  auto causes = cell_latch_causes(latch_component_states_locked());
  const bool latched = !causes.empty();
  return CellLatch{latched, std::move(causes)};
}

void ResourceAddressedExecutionKernel::note_cell_latch_causes_locked() noexcept {
  struct Gather final : CellLatchCauseVisitor {
    explicit Gather(ResourceAddressedExecutionKernel& owner) : kernel(owner) {}
    bool stop_unconfirmed(const std::string& component_id) const noexcept override {
      return kernel.stop_unconfirmed_locked(component_id);
    }
    void cause(const std::string& component_id, const CellLatchCauseKind kind, const Fault* fault,
               const ComponentStop* stop, const bool unconfirmed) noexcept override {
      if (!kernel.cell_latch_episode_open_) {
        kernel.cell_latch_episode_open_ = true;
        const auto number = ++kernel.cell_latch_episode_;
        auto& opened = kernel.cell_latch_episodes_[number % kCellLatchEpisodeCapacity];
        opened.number = number;
        opened.latched_at_ns = kernel.clock_.now();
        opened.count = 0U;
        opened.more = 0U;
        latched_now = true;
      }
      auto& episode = kernel.cell_latch_episodes_[kernel.cell_latch_episode_ %
                                                  kCellLatchEpisodeCapacity];
      const auto end = episode.causes.begin() + static_cast<std::ptrdiff_t>(episode.count);
      const auto id = std::string_view(component_id)
                          .substr(0U, episode.causes[0].component_id.bytes.size());
      // One entry per component and kind of cause: the first keeps its code.
      if (std::any_of(episode.causes.begin(), end, [&](const auto& kept) {
            return kept.kind == kind && kept.component_id.view() == id;
          }))
        return;
      if (episode.count == episode.causes.size()) {
        ++beyond;
        return;
      }
      auto& row = episode.causes[episode.count++];
      std::copy_n(id.data(), id.size(), row.component_id.bytes.data());
      row.component_id.length = static_cast<std::uint16_t>(id.size());
      row.kind = kind;
      row.code = {};
      if (fault != nullptr)
        row.code = to_string(fault->code);
      else if (stop != nullptr)
        row.code = to_string(stop->code);
      else if (unconfirmed)
        row.code = kStopUnconfirmedReason;
    }
    ResourceAddressedExecutionKernel& kernel;
    std::uint32_t beyond{};
    bool latched_now{};
  } gather(*this);
  visit_cell_latch_causes(component_states_, gather);
  if (!cell_latch_episode_open_) return;  // busy, but nothing latches it yet
  auto& episode = cell_latch_episodes_[cell_latch_episode_ % kCellLatchEpisodeCapacity];
  episode.more = std::max(episode.more, gather.beyond);
  if (!gather.latched_now) return;
  episode.latched_count = episode.count;
  episode.latched_more = episode.more;
  post_cell_latch_row_locked(true, episode.latched_at_ns);
}

void ResourceAddressedExecutionKernel::post_cell_latch_row_locked(
    const bool latched, const std::int64_t occurred_at_ns) noexcept {
  JournalCellLatchChanged row;
  row.latched = latched;
  row.occurred_at_ns = occurred_at_ns;
  row.episode = cell_latch_episode_;
  // A full queue drops the row and counts it, as any other.
  post_stop_journal_record_locked(JournalRecord{std::move(row), "cell_latch_changed"});
}

std::uint64_t ResourceAddressedExecutionKernel::copy_journal_cell_latch_rows(
    std::span<JournalRecord> taken) noexcept {
  std::uint64_t lost = 0U;
  const JournalRecord* first_lost = nullptr;
  for (auto& record : taken) {
    auto* row = std::get_if<JournalCellLatchChanged>(&record.payload);
    if (row == nullptr) continue;
    CellLatchEpisode episode;
    {
      std::lock_guard state_lock(state_mutex_);
      episode = cell_latch_episodes_[row->episode % kCellLatchEpisodeCapacity];
    }
    if (episode.number != row->episode) {
      // Its ring place was reused before the copy: the row is not written.
      record.skipped = true;
      ++lost;
      if (first_lost == nullptr) first_lost = &record;
      continue;
    }
    const auto count = row->latched ? episode.latched_count : episode.count;
    row->more_causes = row->latched ? episode.latched_more : episode.more;
    if (!row->latched)
      row->duration_ns = std::max<std::int64_t>(0, row->occurred_at_ns - episode.latched_at_ns);
    row->causes.reserve(count);
    for (std::size_t index = 0U; index < count; ++index) {
      const auto& kept = episode.causes[index];
      CellLatchRecordCause cause{std::string(kept.component_id.view()), kept.kind, {}};
      if (!kept.code.empty()) cause.code = std::string(kept.code);
      row->causes.push_back(std::move(cause));
    }
  }
  if (lost != 0U) {
    std::lock_guard state_lock(state_mutex_);
    note_journal_records_lost_locked(*first_lost, lost, journal_records_lost_error());
  }
  return lost;
}

bool ResourceAddressedExecutionKernel::cell_settled_locked() const {
  return std::all_of(component_states_.begin(), component_states_.end(), [&](const auto& state) {
    return latch_exempt(state, component_states_) ||
           (component_healthy(state) && state.activity == ComponentActivity::kIdle &&
            !stop_unconfirmed_locked(state.component_id));
  });
}

void ResourceAddressedExecutionKernel::refresh_cell_latch_locked(const bool arm) noexcept {
  if (arm) cell_latch_armed_ = true;
  if (!cell_latch_armed_) return;
  if (!cell_settled_locked()) {
    note_cell_latch_causes_locked();
  } else {
    cell_latch_armed_ = false;
    if (std::exchange(cell_latch_episode_open_, false))
      post_cell_latch_row_locked(false, clock_.now());
  }
  // Every operation's retry eligibility reads the latch.
  const bool latched = cell_latched_locked();
  if (std::exchange(cell_latch_assessed_, latched) != latched) mark_recovery_assessments_locked();
}

bool ResourceAddressedExecutionKernel::cell_latched_locked() const {
  // The same causes `get_cell_latch` lists, read in place.
  if (!cell_latch_armed_) return false;
  struct Any final : CellLatchCauseVisitor {
    explicit Any(const ResourceAddressedExecutionKernel& owner) : kernel(owner) {}
    bool stop_unconfirmed(const std::string& component_id) const noexcept override {
      return kernel.stop_unconfirmed_locked(component_id);
    }
    void cause(const std::string&, CellLatchCauseKind, const Fault*, const ComponentStop*,
               bool) noexcept override {
      found = true;
    }
    const ResourceAddressedExecutionKernel& kernel;
    bool found{};
  } any(*this);
  visit_cell_latch_causes(component_states_, any);
  return any.found;
}

std::optional<ErrorDTO> ResourceAddressedExecutionKernel::cell_latch_refusal_locked() const {
  if (!cell_latched_locked()) return std::nullopt;
  return MakeError("cell_latched", ErrorReason::cell_latched);
}

bool ResourceAddressedExecutionKernel::execution_in_progress_locked() const {
  return program_cycle_claim_run_.has_value() || !immediate_step_engines_.empty() ||
         std::any_of(active_operations_.begin(), active_operations_.end(), [](const auto& row) {
           return !terminal(row.second->state.state);
         });
}

}  // namespace manyforge::core
