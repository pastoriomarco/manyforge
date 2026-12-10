#pragma once

// Runtime-unit steps shared by the Apply convergence coordinator and the
// active-runtime coordinator (OD-512): one dependency order, one expectation
// and one presence-ingestion rule. `Error` is the calling coordinator's error
// type; `scope` names the coordinator in the failure text.

#include "manyforge_component_manager/manager_runtime_convergence_coordinator.hpp"
#include "manyforge_component_manager/runtime_convergence.hpp"
#include "manyforge_component_manager/runtime_observation.hpp"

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
[[noreturn]] void Fail(const std::string_view scope,
                       const std::string_view detail) {
  std::string message(scope);
  message += ' ';
  message += detail;
  throw Error(message);
}

/// Start order of the plan rows: dependencies first, ties by runtime-unit id.
/// Refuses duplicate ids, undeclared dependencies and cycles.
template <typename Error>
[[nodiscard]] std::vector<std::size_t>
DependencyOrder(const std::vector<RuntimeUnitConvergencePlanRowDTO> &plans,
                const std::string_view scope) {
  std::map<std::string, std::size_t> indexes;
  for (std::size_t index = 0U; index < plans.size(); ++index) {
    if (!indexes.emplace(plans[index].runtime_unit_id.value(), index).second) {
      Fail<Error>(scope, "plan contains a duplicate runtime-unit identity");
    }
  }
  std::vector<std::size_t> indegree(plans.size(), 0U);
  std::vector<std::vector<std::size_t>> dependents(plans.size());
  for (std::size_t index = 0U; index < plans.size(); ++index) {
    for (const auto &dependency : plans[index].dependency_runtime_unit_ids) {
      const auto found = indexes.find(dependency.value());
      if (found == indexes.end()) {
        Fail<Error>(scope, "plan contains an undeclared dependency");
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
    Fail<Error>(scope, "plan dependency graph is cyclic");
  }
  return order;
}

template <typename Error>
[[nodiscard]] RuntimeLifecycleControl
ToObservationLifecycle(const manyforge::core::RuntimeLifecycleControl lifecycle,
                       const std::string_view scope) {
  switch (lifecycle) {
  case manyforge::core::RuntimeLifecycleControl::kManagerManaged:
    return RuntimeLifecycleControl::kManagerManaged;
  case manyforge::core::RuntimeLifecycleControl::kExternallyManaged:
    return RuntimeLifecycleControl::kExternallyManaged;
  }
  Fail<Error>(scope, "plan has an unknown lifecycle owner");
}

template <typename Error>
[[nodiscard]] RuntimeUnitExpectation
MakeExpectation(const RuntimeUnitConvergencePlanRowDTO &row,
                const std::string_view scope) {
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
      ToObservationLifecycle<Error>(row.lifecycle_control, scope),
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
    const std::string_view scope) {
  try {
    VerifyRuntimeContractAdmission(plan);
  } catch (const std::exception &error) {
    throw Error(error.what());
  } catch (...) {
    Fail<Error>(scope, "contract admission failed");
  }
}

template <typename Error>
[[nodiscard]] ProcessPresenceObservation
ObserveProcess(IRuntimeUnitProcessPort &port,
               const RuntimeUnitConvergenceQueryDTO &query,
               const std::string_view scope) {
  try {
    return port.ObserveProcess(query);
  } catch (const std::exception &error) {
    Fail<Error>(scope, std::string("process observation failed: ") +
                           error.what());
  } catch (...) {
    Fail<Error>(scope, "process observation failed");
  }
}

template <typename Error>
void IngestPresence(RuntimeObservationReducer &reducer,
                    const RuntimeUnitConvergenceQueryDTO &query,
                    const ProcessPresenceObservation &sample,
                    const std::string_view scope) {
  if (sample.runtime_unit_id() != query.plan.runtime_unit_id.value() ||
      !reducer.ObserveProcess(sample)) {
    Fail<Error>(scope,
                "process port returned rejected or foreign presence evidence");
  }
}

/// Ingests the presence an EnsureRunning returned; a new observer instance
/// replaces the previous one.
template <typename Error>
void IngestEnsuredPresence(RuntimeObservationReducer &reducer,
                           const RuntimeUnitConvergenceQueryDTO &query,
                           const ProcessPresenceObservation &before,
                           const ProcessPresenceObservation &after,
                           const std::string_view scope) {
  if (after.runtime_unit_id() != query.plan.runtime_unit_id.value()) {
    Fail<Error>(scope, "process Ensure returned foreign presence evidence");
  }
  const bool accepted =
      after.observer_instance_id() == before.observer_instance_id()
          ? reducer.ObserveProcess(after)
          : reducer.ReplaceProcessObserver(after);
  if (!accepted) {
    Fail<Error>(scope, "process Ensure returned rejected presence evidence");
  }
}

}  // namespace manyforge::component_manager::runtime_unit_steps
