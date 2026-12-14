#pragma once

// The execution host's simulator element (contract §5.9, O13, OD-427): one
// `simulation_*` request on the Scenario's simulator component, with the
// results, codes and texts of the runner's simulator port
// (manyforge_ros/program_simulation_port.py over simulation_control.py).
// ROS-free: the clients are the component adapter's (ISimulationRequests).

#include "execution_host_engine_elements.hpp"

#include <manyforge_roboplan/simulator_component_adapter.hpp>

#include <stop_token>
#include <variant>

namespace manyforge::roboplan_backend::host_detail::engine_elements {

/// Serves one simulator request on `requests` (null: the Scenario has no
/// simulator component, refused `program_runtime_owner_unavailable`):
///
///   simulator_simulation_reset           SimulationResetMembers {}       ResetSimulation (scope state)
///   simulator_simulation_set_state       {state: play|pause}             SetSimulationState
///   simulator_simulation_step            {steps}                         StepSimulation
///   simulator_simulation_set_entity_pose {entity, pose: {frame_id,       SetEntityState
///                                         position_m, orientation_xyzw
///                                         | orientation_rpy_deg}}
///
/// `body` is the row's typed body table. The end's outcome: `succeeded`; `failed` with
/// `simulation_control_failed` carrying the client's text as outside text (a service not
/// available, a response timeout, a refused result) or
/// `simulation_control_exception` carrying the reason of the client's refusal of its input
/// (a step count outside 1 to 1000000, an invalid pose); `interrupted` with
/// `simulation_request_cancelled` once `cancel` was requested: the call is never withdrawn,
/// it settles first and its result is fenced. Outside text is cut at the 1 KiB ceiling.
[[nodiscard]] std::variant<SimulationEnd, core::ErrorDTO> ServeSimulationRequest(
    ISimulationRequests *requests, link::L1Request row, const void *body, const std::stop_token &cancel) noexcept;

}  // namespace manyforge::roboplan_backend::host_detail::engine_elements
