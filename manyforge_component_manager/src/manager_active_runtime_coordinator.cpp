#include "manyforge_component_manager/manager_active_runtime_coordinator.hpp"

#include "manyforge_component_manager/manager_runtime_convergence_coordinator.hpp"
#include "runtime_unit_steps_internal.hpp"
#include <manyforge_core/types/typed_error.hpp>

#include <algorithm>
#include <exception>
#include <string>
#include <utility>

namespace manyforge::component_manager {
namespace {

using manyforge::core::NamedApplyPublicationTransactionDTO;
using manyforge::core::RuntimeEpoch;

using Error = ManagerActiveRuntimeCoordinatorError;

[[noreturn]] void Fail(std::string path, const core::ProblemKind kind,
                       std::optional<core::ErrorDTO> cause = std::nullopt) {
  throw Error(std::move(path), kind, std::nullopt, {}, std::move(cause));
}

[[nodiscard]] RuntimeUnitConvergenceQueryDTO
MakeQuery(const ManagerActiveRuntimePlanDTO &plan,
          const RuntimeUnitConvergencePlanRowDTO &row) {
  const auto *transaction = std::get_if<NamedApplyPublicationTransactionDTO>(
      &plan.active_publication.request.transaction_ref);
  if (!plan.runtime_convergence_intent_digest.has_value()) {
    Fail("active_publication.transaction_ref",
         core::ProblemKind::missing);
  }
  const auto &request = plan.active_publication.request;
  const auto query =
      transaction != nullptr
          ? RuntimeUnitConvergenceQueryDTO{transaction->apply_id,
                                           transaction->apply_generation,
                                           request.candidate_retained_bundle_id,
                                           request.candidate_graph_revision,
                                           *plan.runtime_convergence_intent_digest,
                                           row}
          : [&]() {
              const auto *bootstrap = std::get_if<
                  manyforge::core::BootstrapPublicationTransactionDTO>(
                  &request.transaction_ref);
              if (bootstrap == nullptr) {
                Fail("active_publication.transaction_ref",
                     core::ProblemKind::unknown_reference);
              }
              return RuntimeUnitConvergenceQueryDTO{
                  bootstrap->bootstrap_id,
                  bootstrap->bootstrap_generation,
                  request.candidate_retained_bundle_id,
                  request.candidate_graph_revision,
                  *plan.runtime_convergence_intent_digest,
                  row};
            }();
  if (!query.valid()) {
    Fail("runtime_unit_query", core::ProblemKind::invalid_value);
  }
  return query;
}

[[nodiscard]] std::optional<RuntimeUnitSourceReport>
ObserveProgress(IRuntimeUnitProgressPort &port,
                const RuntimeUnitConvergenceQueryDTO &query,
                const RuntimeEpoch &runtime_epoch) {
  try {
    return port.ObserveProgress(query, runtime_epoch);
  } catch (const std::exception &error) {
    Fail("runtime_units.process", core::ProblemKind::integrity_failed,
         ManagerCauseOf(error, "apply_fence_evidence_failed",
                        "component_manager"));
  } catch (...) {
    Fail("runtime_units.process", core::ProblemKind::integrity_failed);
  }
}

} // namespace

bool ManagerActiveRuntimePlanDTO::valid() const noexcept {
  if (!active_publication.valid() ||
      runtime_units.size() > kMaximumRuntimeUnits) {
    return false;
  }
  const bool named =
      std::holds_alternative<NamedApplyPublicationTransactionDTO>(
          active_publication.request.transaction_ref);
  if ((named && !runtime_convergence_intent_digest.has_value()) ||
      (!named && (runtime_convergence_intent_digest.has_value() !=
                  !runtime_units.empty()))) {
    return false;
  }
  for (std::size_t index = 0U; index < runtime_units.size(); ++index) {
    if (!runtime_units[index].valid() ||
        (index > 0U && !(runtime_units[index - 1U].runtime_unit_id <
                         runtime_units[index].runtime_unit_id))) {
      return false;
    }
    for (const auto &dependency :
         runtime_units[index].dependency_runtime_unit_ids) {
      const auto found = std::lower_bound(
          runtime_units.begin(), runtime_units.end(), dependency,
          [](const auto &row, const auto &runtime_unit_id) {
            return row.runtime_unit_id < runtime_unit_id;
          });
      if (found == runtime_units.end() ||
          found->runtime_unit_id != dependency) {
        return false;
      }
    }
  }
  return true;
}

bool ManagerBootstrapRuntimePlanDTO::valid() const noexcept {
  if (retained_bundle_id.empty() || graph_revision.empty() ||
      admission_digest.empty() || runtime_units.empty() ||
      runtime_units.size() > kMaximumRuntimeUnits) {
    return false;
  }
  return std::all_of(runtime_units.begin(), runtime_units.end(),
                     [](const auto &row) { return row.valid(); }) &&
         std::adjacent_find(runtime_units.begin(), runtime_units.end(),
                            [](const auto &left, const auto &right) {
                              return !(left.runtime_unit_id <
                                       right.runtime_unit_id);
                            }) == runtime_units.end();
}

DurableManagerActiveRuntimePlanSource::DurableManagerActiveRuntimePlanSource(
    const SqliteActiveBundlePublicationStore &publication_store,
    const SqliteManagerApplyJournal &apply_journal,
    std::optional<ManagerBootstrapRuntimePlanDTO> bootstrap_plan)
    : publication_store_(publication_store), apply_journal_(apply_journal),
      bootstrap_plan_(std::move(bootstrap_plan)) {
  if (bootstrap_plan_.has_value() && !bootstrap_plan_->valid()) {
    throw core::ProblemError("bootstrap_plan", core::ProblemKind::invalid_value);
  }
}

ManagerActiveRuntimePlanDTO
DurableManagerActiveRuntimePlanSource::ReadCurrentPlan() const {
  const auto integrity = publication_store_.VerifyIntegrity();
  if (!integrity.current_generation.nonzero()) {
    Fail("active_publication", core::ProblemKind::missing);
  }
  const auto current = publication_store_.ReadActiveBundlePublication(
      integrity.current_generation);
  if (!current.ok() || !current.value().valid()) {
    Fail("active_publication", core::ProblemKind::integrity_failed);
  }
  const auto &receipt = current.value();
  const auto *transaction = std::get_if<NamedApplyPublicationTransactionDTO>(
      &receipt.request.transaction_ref);
  if (transaction == nullptr) {
    if (!bootstrap_plan_.has_value()) {
      ManagerActiveRuntimePlanDTO empty{receipt, std::nullopt, {}};
      if (!empty.valid()) {
        Fail("bootstrap_plan", core::ProblemKind::invalid_value);
      }
      return empty;
    }
    if (bootstrap_plan_->retained_bundle_id !=
            receipt.request.candidate_retained_bundle_id ||
        bootstrap_plan_->graph_revision !=
            receipt.request.candidate_graph_revision) {
      Fail("bootstrap_plan", core::ProblemKind::mismatch);
    }
    ManagerActiveRuntimePlanDTO active{receipt,
                                       bootstrap_plan_->admission_digest,
                                       bootstrap_plan_->runtime_units};
    if (!active.valid()) {
      Fail("bootstrap_plan", core::ProblemKind::invalid_value);
    }
    return active;
  }

  const auto durable_publication = apply_journal_.ReadPublicationReceipt(
      transaction->apply_id, transaction->apply_generation);
  const auto runtime_intent = apply_journal_.ReadRuntimeConvergenceIntent(
      transaction->apply_id, transaction->apply_generation);
  if (!durable_publication.has_value() || !runtime_intent.has_value() ||
      durable_publication->publication.publication_receipt != receipt ||
      runtime_intent->runtime_convergence_intent.apply_id !=
          transaction->apply_id ||
      runtime_intent->runtime_convergence_intent.apply_generation !=
          transaction->apply_generation ||
      runtime_intent->runtime_convergence_intent.candidate_retained_bundle_id !=
          receipt.request.candidate_retained_bundle_id ||
      runtime_intent->runtime_convergence_intent.candidate_graph_revision !=
          receipt.request.candidate_graph_revision) {
    Fail("journal.runtime_convergence_intent", core::ProblemKind::mismatch);
  }
  ManagerActiveRuntimePlanDTO result{
      receipt,
      runtime_intent->runtime_convergence_intent_digest,
      runtime_intent->runtime_convergence_intent.runtime_units,
  };
  // Validity is a pure function of the value: a plan exactly equal to the
  // last one accepted here is not re-validated (no runtime-contract digest is
  // recomputed for unchanged durable evidence).
  std::lock_guard verified_lock(verified_plan_mutex_);
  if (verified_plan_ != result) {
    verified_plan_.reset();
    if (!result.valid()) {
      Fail("runtime_plan", core::ProblemKind::invalid_value);
    }
    verified_plan_ = result;
  }
  return result;
}

ManagerActiveRuntimeProcessEffectUncertainError::
    ManagerActiveRuntimeProcessEffectUncertainError(
        std::string path, const core::ProblemKind kind,
        const ManagerActiveRuntimeProcessEffect effect,
        RuntimeUnitConvergenceQueryDTO recovery_query,
        std::optional<core::ErrorDTO> cause)
    : ManagerActiveRuntimeCoordinatorError(std::move(path), kind, std::nullopt,
                                          {}, std::move(cause)),
      effect_(effect), recovery_query_(std::move(recovery_query)) {}

ManagerActiveRuntimeProcessEffect
ManagerActiveRuntimeProcessEffectUncertainError::effect() const noexcept {
  return effect_;
}

const RuntimeUnitConvergenceQueryDTO &
ManagerActiveRuntimeProcessEffectUncertainError::recovery_query()
    const noexcept {
  return recovery_query_;
}

ManagerActiveRuntimeCoordinator::ManagerActiveRuntimeCoordinator(
    const IManagerActiveRuntimePlanSource &plan_source,
    IRuntimeUnitProcessPort &process_port,
    IRuntimeUnitProgressPort &progress_port,
    RuntimeObservationReducer::Clock clock_ns,
    RuntimePreStartGuard pre_start_guard)
    : plan_source_(plan_source), process_port_(process_port),
      progress_port_(progress_port), clock_ns_(std::move(clock_ns)),
      pre_start_guard_(std::move(pre_start_guard)) {
  if (!clock_ns_) {
    throw core::ProblemError("clock_ns", core::ProblemKind::missing);
  }
  if (!pre_start_guard_) {
    pre_start_guard_ = [] {};
  }
}

ManagerActiveRuntimeConvergenceResult
ManagerActiveRuntimeCoordinator::Observe() {
  return Converge(ConvergenceMode::kObserveOnly);
}

ManagerActiveRuntimeConvergenceResult
ManagerActiveRuntimeCoordinator::Initialize() {
  return Converge(ConvergenceMode::kInitialize);
}

ManagerActiveRuntimeConvergenceResult
ManagerActiveRuntimeCoordinator::Converge(const ConvergenceMode mode) {
  std::lock_guard operation_lock(operation_mutex_);
  auto plan = plan_source_.ReadCurrentPlan();
  // observation_plan_ holds only a plan this check already accepted; validity
  // is a pure function of the value, so an exactly equal plan is not
  // re-validated (its runtime-contract digests are not recomputed).
  if ((!observation_plan_.has_value() || *observation_plan_ != plan) &&
      !plan.valid()) {
    Fail("runtime_plan", core::ProblemKind::invalid_value);
  }
  const auto order = runtime_unit_steps::DependencyOrder<Error>(plan.runtime_units);
  std::vector<std::string> declared_ids;
  std::vector<RuntimeUnitExpectation> expectations;
  declared_ids.reserve(plan.runtime_units.size());
  expectations.reserve(plan.runtime_units.size());
  for (const auto &row : plan.runtime_units) {
    declared_ids.push_back(row.runtime_unit_id.value());
    expectations.push_back(runtime_unit_steps::MakeExpectation<Error>(row));
  }
  if (!observation_plan_.has_value() || *observation_plan_ != plan) {
    observation_reducer_.emplace(clock_ns_, std::move(declared_ids));
    observation_plan_ = plan;
  }
  auto &reducer = *observation_reducer_;

  for (const auto index : order) {
    const auto &row = plan.runtime_units[index];
    const auto query = MakeQuery(plan, row);
    auto process = runtime_unit_steps::ObserveProcess<Error>(
        process_port_, query, "apply_fence_evidence_failed");
    runtime_unit_steps::IngestPresence<Error>(reducer, query, process);
    if (mode == ConvergenceMode::kInitialize &&
        row.lifecycle_control ==
            manyforge::core::RuntimeLifecycleControl::kManagerManaged &&
        process.state() != ProcessPresenceState::kPresent) {
      runtime_unit_steps::RequireRuntimeContractAdmission<Error>(
          query.plan, "apply_fence_evidence_failed");
      // A generation replacement is certain and must not be translated into
      // an effect-uncertain EnsureRunning failure.
      pre_start_guard_();
      try {
        const auto ensured = process_port_.EnsureRunning(query);
        runtime_unit_steps::IngestEnsuredPresence<Error>(reducer, query, process,
                                                  ensured);
        process = ensured;
      } catch (const manyforge::core::TypedError &) {
        // A typed answer keeps its code, reason and details (`effect`
        // included); the outcome stays unknown to the caller.
        throw;
      } catch (const std::exception &error) {
        throw ManagerActiveRuntimeProcessEffectUncertainError(
            "runtime_units.process", core::ProblemKind::integrity_failed,
            ManagerActiveRuntimeProcessEffect::kStart, query,
            ManagerCauseOf(error, "apply_fence_evidence_failed",
                           "component_manager"));
      } catch (...) {
        throw ManagerActiveRuntimeProcessEffectUncertainError(
            "runtime_units.process", core::ProblemKind::integrity_failed,
            ManagerActiveRuntimeProcessEffect::kStart, query);
      }
    }
    if (process.state() == ProcessPresenceState::kPresent) {
      const auto report = ObserveProgress(
          progress_port_, query, RuntimeEpoch(process.process_incarnation()));
      if (report.has_value() && !reducer.IngestSourceReport(*report)) {
        Fail("runtime_units.process", core::ProblemKind::mismatch);
      }
    }
  }

  auto observations = reducer.Evaluate(expectations);
  const bool converged = std::all_of(
      observations.observations().begin(), observations.observations().end(),
      [](const auto &observation) { return observation.converged(); });
  if (plan_source_.ReadCurrentPlan() != plan) {
    Fail("runtime_plan", core::ProblemKind::stale);
  }
  return {std::move(plan), std::move(observations),
          converged ? ManagerActiveRuntimeConvergenceState::kConverged
                    : ManagerActiveRuntimeConvergenceState::kPending};
}

ManagerActiveRuntimeShutdownResult ManagerActiveRuntimeCoordinator::Shutdown() {
  std::lock_guard operation_lock(operation_mutex_);
  auto plan = plan_source_.ReadCurrentPlan();
  if (!plan.valid()) {
    Fail("runtime_plan", core::ProblemKind::invalid_value);
  }
  auto order = runtime_unit_steps::DependencyOrder<Error>(plan.runtime_units);
  std::reverse(order.begin(), order.end());
  std::vector<ProcessPresenceObservation> final_observations;
  final_observations.reserve(order.size());
  for (const auto index : order) {
    const auto &row = plan.runtime_units[index];
    const auto query = MakeQuery(plan, row);
    auto process = runtime_unit_steps::ObserveProcess<Error>(
        process_port_, query, "apply_fence_evidence_failed");
    if (row.lifecycle_control ==
            manyforge::core::RuntimeLifecycleControl::kManagerManaged &&
        process.state() != ProcessPresenceState::kAbsent) {
      try {
        process = process_port_.EnsureStopped(query);
      } catch (const std::exception &error) {
        throw ManagerActiveRuntimeProcessEffectUncertainError(
            "runtime_units.process", core::ProblemKind::integrity_failed,
            ManagerActiveRuntimeProcessEffect::kStop, query,
            ManagerCauseOf(error, "apply_fence_evidence_failed",
                           "component_manager"));
      } catch (...) {
        throw ManagerActiveRuntimeProcessEffectUncertainError(
            "runtime_units.process", core::ProblemKind::integrity_failed,
            ManagerActiveRuntimeProcessEffect::kStop, query);
      }
      if (process.runtime_unit_id() != row.runtime_unit_id.value() ||
          process.state() != ProcessPresenceState::kAbsent) {
        throw ManagerActiveRuntimeProcessEffectUncertainError(
            "runtime_units.process", core::ProblemKind::mismatch,
            ManagerActiveRuntimeProcessEffect::kStop, query);
      }
    }
    final_observations.push_back(std::move(process));
  }
  if (plan_source_.ReadCurrentPlan() != plan) {
    Fail("runtime_plan", core::ProblemKind::stale);
  }
  return {std::move(plan), std::move(final_observations)};
}

} // namespace manyforge::component_manager
