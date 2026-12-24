#pragma once

#include <cstddef>

namespace manyforge::engine_link {

/// An inline wait can hold a request and its cancel.
inline constexpr std::size_t kInlineWaitRequests = 2U;

/// The request routes a run's leaves hold at most (N5): each wait's inline
/// entries (wait.hpp) and one kept past its result per leaf
/// (`facts_follow_result`).
[[nodiscard]] constexpr std::size_t RunNodeRoutes(const std::size_t leaves) noexcept {
  return (kInlineWaitRequests + 1U) * leaves;
}

/// The Stop share of the run's own routes (OD-495 (8) rule 2): the engine's
/// Stops of a run go on routes sized at its open, never on the shared owner
/// routes; every other source of those routes is counted too
/// (RunWorkRoutes), so no other request takes a Stop's place. Each Stop source counted at its
/// structural maximum, a Stop holding its route until the Stop ends:
/// - a leaf's `simulation_not_playing` Stop of its groups (RunOwner, leaf
///   end `kNotStarted`): at most one per leaf (a leaf ends once per attempt,
///   and the moving actions stay disabled while a Stop is pending,
///   `containment_pending`);
/// - the failure pause's Stop (RunOwner::PauseStop): one per tick round with
///   a new hold, each hold a leaf's: at most one per leaf;
/// - the publication-fault Stop (RunOwner::OnPublicationFault): one, the
///   run's publisher latches its fault once (ValuePublisher::Latch);
/// - the Program Stop of the run's Reset (CycleOwner, phase kStopping): one.
[[nodiscard]] constexpr std::size_t RunStopRoutes(const std::size_t leaves) noexcept {
  return 2U * leaves + 2U;
}

/// The work share of the run's own routes (OD-497 (29a), (29c)): the run
/// owner's Program-dependent requests go on the routes sized at its open,
/// never on the shared owner routes. Each source counted at its structural maximum, a
/// request holding its route until its result:
/// - one preparation route retained for F10 and its discard per moving
///   robot, bounded by two per leaf. Never consume a Stop route.
/// - one reserved arm per moving robot (A1), bounded by one per leaf.
///   Its node route can overlap a fresh Start until not_started arrives.
///   Disarm uses the discard share above. This extra room is L1 only.
/// - a motion-attention check (Resume's per held motion, or Retry's): one
///   per leaf (one command row at a time, CycleOwner G.11);
/// - an operation recovery (a Resume's or a manual handover's cleanup per
///   held node, an offer's owner action): one per leaf;
/// - a failure hold's close and its releases (Continue, a manual result, a
///   branch's ending): two per leaf (the close, then the selection's and
///   the node's release);
/// - AfterResult bookkeeping: one per leaf (it keeps the leaf's route until
///   its answer, the one RunNodeRoutes keeps past its result);
/// - a command row's own request (start or release a selection, release a
///   Halt, a manual handover's read, an operator value edit's one frame):
///   one;
/// - the Mock pause: one, the latest snapshot sent at its answer (29c);
/// - the run's value frames (OD-510 (9)): the level frame of
///   `motion_group_state.<group>`, one in flight, the latest values sent at
///   its answer: one; the source's baseline (or the one after its ready
///   fact) and its one loss declaration: two; a grasp-lost write: one per
///   leaf (a target's next loss needs that leaf's next grasp).
[[nodiscard]] constexpr std::size_t RunWorkRoutes(const std::size_t leaves) noexcept {
  return 9U * leaves + 5U;
}

/// A run's routes on L1 (`open_run` `route_capacity`): its leaves', its
/// Stops' and its work's (the Stops and the work are L1 requests; the L2/L3
/// capacity notices carry RunNodeRoutes only).
[[nodiscard]] constexpr std::size_t RunRoutes(const std::size_t leaves) noexcept {
  return RunNodeRoutes(leaves) + RunStopRoutes(leaves) + RunWorkRoutes(leaves);
}

/// The run's urgent Stops (OD-541 (2), C17): the run is one urgent producer;
/// at most one of its Stops awaits the host's acceptance, the next ones wait
/// in the run's FIFO, sized at open to every Stop the run can have at once:
/// its owner Stops (RunStopRoutes) and its leaves' own Stops (`kernel.cell_stop`,
/// `motion.stop_groups`: a leaf holds one request at a time, so one per leaf).
/// Each queued Stop keeps its encoded command (kMaxUrgentCommandBytes).
[[nodiscard]] constexpr std::size_t RunUrgentStops(const std::size_t leaves) noexcept {
  return RunStopRoutes(leaves) + leaves;
}

/// OpenRunMembers carries RunRoutes(leaves). The fixed term is smaller
/// than one leaf's share, so division recovers the exact leaf count.
[[nodiscard]] constexpr std::size_t RunUrgentStopsForRoutes(const std::size_t routes) noexcept {
  constexpr auto per_leaf = RunRoutes(1U) - RunRoutes(0U);
  static_assert(RunRoutes(0U) < per_leaf);
  return RunUrgentStops(routes / per_leaf);
}

}  // namespace manyforge::engine_link
