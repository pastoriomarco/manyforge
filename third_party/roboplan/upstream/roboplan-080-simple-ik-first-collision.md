# RoboPlan 0.8.0 first collision rejection in SimpleIk

## Exact upstream source and dependency closure

RoboPlan 0.8.0 from `https://github.com/open-planning/roboplan.git`, commit
`2a6b447e648b1a3337f10cbab995cda0c0a71d55`, tree
`56319fede36b09817b343eefdf43215ee0173f95`. The base includes every patch
in `../patches.sha256` through 0021. The source and dependencies are listed
in `../README.md`. This patch adds no dependencies.

## Minimal reproduction

Use the UR5 gripper test scene. Put a box around the robot and request a
pose within tolerance of the seed. Disable restarts so the test needs no
collision-free random seed. The solver reaches the target and rejects the
configuration. Its boolean result is the same as for a goal far beyond
the arm's reach.

## Impact

A caller diagnosing a failed solve needs the actual rejected configuration
to inspect the blocking pair in the same scene. A second solve may return
different joint values. A rejection identifies one blocked configuration.
It does not establish that every configuration was blocked.

## Smallest patch

`0022-simple-ik-first-collision.patch` clears an optional vector at the start
of each solve. After convergence, the existing collision check either accepts
the configuration or rejects it. Only the first rejection copies the full
model positions. The getter returns a const reference usable until the next
solve or solver destruction. Use the scene's joint group `q_indices` to read
the group in solver order.

A later candidate can still succeed. Use the evidence for failure diagnosis
only after the solve has returned false. The patch adds no collision checks,
random draws, restarts or changes to the acceptance criteria.

## Focused regression

`RoboPlanSimpleIkTest.KeepsOnlyFirstCollisionRejectionPerSolve` starts
slightly off the exact goal but inside its tolerance. The retained vector
must match the initial full model configuration even after further steps.
An unreachable goal on the same solver must clear the evidence.

Patch application and reversal with zero fuzz reproduced the respective
build digests. Native test execution is pending.

## Sanitizer evidence

No sanitizer run yet.

## Compatibility risk

The new member changes the C++ layout of `SimpleIk`. Rebuild its consumers
together. The first rejection copies one full vector and may allocate.
Measure timing on the target, especially for solves near their time limit.
The existing Python interface stays unchanged.

## Intended upstream contract

Expose the first collision rejection of a converged pose for diagnostics
without changing the solver's result contract or search order.

## Removal predicate

Remove when a released solver provides equivalent evidence and the solver
regression and ManyForge blocked pose tests pass against it.
