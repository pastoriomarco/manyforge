#pragma once

// Runtime-unit steps shared by the Apply convergence coordinator and the
// active-runtime coordinator (OD-512): one dependency order, one expectation
// and one presence-ingestion rule. `Error` is the calling coordinator's error
// type, which carries the typed problem (path, kind) of the failing fact.

#include "manyforge_component_manager/manager_runtime_convergence_coordinator.hpp"
#include "manyforge_component_manager/runtime_convergence.hpp"
#include "manyforge_component_manager/runtime_observation.hpp"

#include <manyforge_core/types/typed_error.hpp>

#include <cstddef>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace manyforge::component_manager::runtime_unit_steps {

template <typename Error>
[[noreturn]] void Fail(const std::string_view path,
                       const manyforge::core::ProblemKind kind,
                       std::optional<manyforge::core::ErrorDTO> cause =
                           std::nullopt) {
  throw Error(std::string(path), kind, std::nullopt, {}, std::move(cause));
}

/// Start order of the plan rows: dependencies first, ties by runtime-unit id.
/// Refuses duplicate ids, undeclared dependencies and cycles.
template <typename Error>
[[nodiscard]] std::vector<std::size_t>
DependencyOrder(const std::vector<RuntimeUnitConvergencePlanRowDTO> &plans) {
  std::map<std::string, std::size_t> indexes;
  for (std::size_t index = 0U; index < plans.size(); ++index) {
    if (!indexes.emplace(plans[index].runtime_unit_id.value(), index).second) {
      Fail<Error>("runtime_units.runtime_unit_id",
                  manyforge::core::ProblemKind::duplicate);
    }
  }
  std::vector<std::size_t> indegree(plans.size(), 0U);
  std::vector<std::vector<std::size_t>> dependents(plans.size());
  for (std::size_t index = 0U; index < plans.size(); ++index) {
    for (const auto &dependency : plans[index].dependency_runtime_unit_ids) {
      const auto found = indexes.find(dependency.value());
      if (found == indexes.end()) {
        Fail<Error>("runtime_units.dependency_runtime_unit_ids",
                    manyforge::core::ProblemKind::unknown_reference);
      }
      ++indegree[index];
      dependents[found->second].push_back(index);
    }
  }
  std::set<std::pair<std::string, std::size_t>> ready;
  for (std::size_t index = 0U; index < plans.size(); ++index) {
    if (indegree[index] == 0U) {
      ready.emplace(plans[index].runtime_unit_id.value(), index);
    }
  }
  std::vector<std::size_t> order;
  order.reserve(plans.size());
  while (!ready.empty()) {
    const auto current = ready.begin()->second;
    ready.erase(ready.begin());
    order.push_back(current);
    for (const auto dependent : dependents[current]) {
      if (--indegree[dependent] == 0U) {
        ready.emplace(plans[dependent].runtime_unit_id.value(), dependent);
      }
    }
  }
  if (order.size() != plans.size()) {
    Fail<Error>("runtime_units.dependency_runtime_unit_ids",
                manyforge::core::ProblemKind::graph_shape);
  }
  return order;
}

template <typename Error>
[[nodiscard]] RuntimeLifecycleControl
ToObservationLifecycle(const manyforge::core::RuntimeLifecycleControl lifecycle) {
  switch (lifecycle) {
  case manyforge::core::RuntimeLifecycleControl::kManagerManaged:
    return RuntimeLifecycleControl::kManagerManaged;
  case manyforge::core::RuntimeLifecycleControl::kExternallyManaged:
    return RuntimeLifecycleControl::kExternallyManaged;
  }
  Fail<Error>("runtime_units.lifecycle_control",
              manyforge::core::ProblemKind::invalid_value);
}

template <typename Error>
[[nodiscard]] RuntimeUnitExpectation
MakeExpectation(const RuntimeUnitConvergencePlanRowDTO &row) {
  std::vector<std::string> dependencies;
  dependencies.reserve(row.dependency_runtime_unit_ids.size());
  for (const auto &dependency : row.dependency_runtime_unit_ids) {
    dependencies.push_back(dependency.value());
  }
  std::vector<std::string> roles;
  roles.reserve(row.required_runtime_role_ids.size());
  for (const auto &role : row.required_runtime_role_ids) {
    roles.push_back(role.value());
  }
  return RuntimeUnitExpectation(
      row.runtime_unit_id.value(),
      ToObservationLifecycle<Error>(row.lifecycle_control),
      row.product_identity.value(), row.configuration_identity.value(),
      // OD-295 (1)(a): no report-age limit; a report's age is information.
      kManagerRuntimeMaximumPresenceAgeNs, std::nullopt, std::nullopt,
      std::move(dependencies), std::move(roles),
      ManagedCommandSurfaceState::kClosedNoActiveEffect,
      row.runtime_contract_offer_digest.value());
}

template <typename Error>
void RequireRuntimeContractAdmission(
    const RuntimeUnitConvergencePlanRowDTO &plan,
    const std::string_view boundary_code) {
  try {
    VerifyRuntimeContractAdmission(plan);
  } catch (const manyforge::core::ProblemError &error) {
    // The sealed admission's problem, one level out.
    throw Error(error.Within("runtime_units").problem());
  } catch (const std::exception &error) {
    Fail<Error>(
        "runtime_units", manyforge::core::ProblemKind::integrity_failed,
        ManagerCauseOf(error, boundary_code, "component_manager"));
  } catch (...) {
    Fail<Error>("runtime_units",
                manyforge::core::ProblemKind::integrity_failed);
  }
}

template <typename Error>
[[nodiscard]] ProcessPresenceObservation
ObserveProcess(IRuntimeUnitProcessPort &port,
               const RuntimeUnitConvergenceQueryDTO &query,
               const std::string_view boundary_code) {
  try {
    return port.ObserveProcess(query);
  } catch (const std::exception &error) {
    Fail<Error>(
        "runtime_units.process", manyforge::core::ProblemKind::integrity_failed,
        ManagerCauseOf(error, boundary_code, "component_manager"));
  } catch (...) {
    Fail<Error>("runtime_units.process",
                manyforge::core::ProblemKind::integrity_failed);
  }
}

template <typename Error>
void IngestPresence(RuntimeObservationReducer &reducer,
                    const RuntimeUnitConvergenceQueryDTO &query,
                    const ProcessPresenceObservation &sample) {
  if (sample.runtime_unit_id() != query.plan.runtime_unit_id.value() ||
      !reducer.ObserveProcess(sample)) {
    Fail<Error>("runtime_units.process",
                manyforge::core::ProblemKind::mismatch);
  }
}

/// Ingests the presence an EnsureRunning returned; a new observer instance
/// replaces the previous one.
template <typename Error>
void IngestEnsuredPresence(RuntimeObservationReducer &reducer,
                           const RuntimeUnitConvergenceQueryDTO &query,
                           const ProcessPresenceObservation &before,
                           const ProcessPresenceObservation &after) {
  if (after.runtime_unit_id() != query.plan.runtime_unit_id.value()) {
    Fail<Error>("runtime_units.process",
                manyforge::core::ProblemKind::mismatch);
  }
  const bool accepted =
      after.observer_instance_id() == before.observer_instance_id()
          ? reducer.ObserveProcess(after)
          : reducer.ReplaceProcessObserver(after);
  if (!accepted) {
    Fail<Error>("runtime_units.process",
                manyforge::core::ProblemKind::invalid_value);
  }
}

}  // namespace manyforge::component_manager::runtime_unit_steps
