# RoboPlan 0.8.0 stop request for RRT, path shortcutting and SimpleIk

Status: feature gap confirmed by source inspection; the local patch is written
against the exact patched 0.8.0 closure and has not yet been built or run.
Carried locally; not offered upstream (maintainer decision, 2026-12-17)

## Exact upstream source and dependency closure

- Repository: `https://github.com/open-planning/roboplan.git`
- Release: `0.8.0`, commit `2a6b447e648b1a3337f10cbab995cda0c0a71d55`,
  tree `56319fede36b09817b343eefdf43215ee0173f95`
- Base for the local patch: that source plus the carried series 0010 through
  0019 (`patches.sha256`). It touches only `roboplan_rrt`,
  `roboplan_core/path_utils` and `roboplan_simple_ik`; it depends on no other
  patch.
- Dependencies: `pin==4.1.0`, `libpinocchio==4.1.0`, `coal==3.0.3`,
  `libcoal==3.0.3`.

## Minimal reproduction of the gap

`RRT::planToAny` stops only on `max_planning_time` and `max_nodes`
(`roboplan_rrt/src/rrt.cpp`, planning loop). `PathShortcutter::shortcut`
stops only on `max_iters` and `max_convergence_iters`. `SimpleIk::solveIk`
stops only on `max_time` and `max_restarts`. A caller on another
thread cannot end any of them early: with `rrt_star` or `fast_return = false`
RRT spends its whole time budget (5 s by default in ManyForge), and an
unreachable pose goal spends the whole IK budget (1 s in ManyForge, 50
restarts) even when the result is no longer wanted.

## Impact

ManyForge plans in a worker process. Its only way to stop a running plan was
to kill the worker; the next request then started a new process and rebuilt
the scene (about 67 ms for a Lite 6 cell on Thor, about 0.6 s for the E1 UR5
fixture), which delays a Stop's own planning after a discarded blend
preparation.

## Smallest patch

- `RRTOptions::stop_requested`, `PathShortcuttingOptions::stop_requested` and
  `SimpleIkOptions::stop_requested`: optional `std::function<bool()>`, empty by
  default.
- RRT checks it at the top of every planning iteration, beside the time
  limit, and returns the error `RRT planning was stopped.` (any path found so
  far is discarded). The tree-extension walk also checks it per step and
  breaks, so a long greedy extension ends too.
- The shortcutter checks it at the top of every iteration and returns the
  path shortened so far; every applied shortcut was already validated, so the
  path is valid. The final redundant-vertex pass is skipped.
- SimpleIk checks it before every try (the first one and each restart) and
  ends as on its timeout: the closest solution found so far without
  `fast_return`, otherwise failure. One try is at most `max_iters` steps.
- No Python binding change; the field keeps its default there.

## Focused regression

- `RoboPlanRRTTest.PlanningStopRequested`: a 60 s, 10^6-node RRT without fast
  return ends after 50 stop checks with the stop error, within 10 s.
- `RoboPlanPathUtilsTest.testShortcutStopRequested`: a stop before the first
  iteration returns the input path unchanged and calls the check once.
- `RoboPlanSimpleIkTest.StopRequestEndsTheRestarts`: an unreachable goal with a
  60 s budget and 10^6 restarts fails after two tries when the stop is
  requested before the third.

## Sanitizer evidence

Pending a build; the patch adds one callback call per iteration and no
allocation or index arithmetic.

## Compatibility risk

Additive option, empty by default: existing callers are unchanged. Aggregate
initialization that lists every member gains a trailing default member.

## Intended upstream contract

RRT, the path shortcutter and SimpleIk accept a caller stop condition checked
once per iteration or try (the OMPL `PlannerTerminationCondition` pattern), so
a plan can be abandoned within one iteration without a process boundary.

## Removal predicate

Delete after an upstream release provides an equivalent stop condition for
the three loops and the RoboPlan stop tests, the candidate-computer cancellation
rows and the process-client cooperative-cancel rows pass without it.
