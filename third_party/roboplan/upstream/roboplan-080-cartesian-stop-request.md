# RoboPlan 0.8.0 cooperative Cartesian stop

## Exact upstream source and dependency closure

RoboPlan 0.8.0 from https://github.com/open-planning/roboplan.git, commit
`2a6b447e648b1a3337f10cbab995cda0c0a71d55`, tree
`56319fede36b09817b343eefdf43215ee0173f95`, with the patches through 0022
in `../patches.sha256`. No new dependencies.

## Minimal reproduction

Warm a worker with the UR5 fixture. Request a long walk of short Cartesian
strokes and cancel while resolving samples. Before this patch the control
check after plan() can arrive too late for the client to keep the worker.

## Impact

A forced termination loses the loaded scene. The next request pays startup
and scene preparation again.

## Smallest patch

Extend the optional stop predicate from 0020 to Cartesian planning, iterative
IK and TOPPRA. Check each sample and solver iteration, the start of each Bounded run
and the velocity bound callback. The callback has no failure return, so a
private exception unwinds to generate() without returning partial bounds.
The caller supplies a persistent stop condition and checks its own reason
when planning fails. Ordinary requests without a solver deadline retain
their existing client timeout. The worker termination fallback still covers
blocking calls, including a QP solve, scene operations, grid construction,
TOPPRA's internal passes and bulk trajectory evaluation.

## Focused regression

CartesianPlannerTest covers stopping before entry, after the first IK
iteration, between targets, in velocity bounds and at the final timing check.
Compare every timestamp, position, velocity and acceleration with and without
a never-triggered predicate in both timing modes. ManyForge checks both typed
outcomes and that the same child serves a subsequent request within the same
scene after cancellation. These native tests pass. The stop latency is not measured.

## Sanitizer evidence

No sanitizer run yet.

## Compatibility risk

Three C++ option types change layout. Rebuild consumers together. Callbacks
must remain valid through the synchronous call. The predicate must be cheap,
nonblocking and remain true once triggered. Polling adds work even on success.

## Intended upstream contract

Allow callers to interrupt resolution and timing without returning a partial
trajectory. Leave all numerical operations and sample steps unchanged.

## Removal predicate

Remove when a released equivalent passes the focused tests and target latency
checks without the local patch.
