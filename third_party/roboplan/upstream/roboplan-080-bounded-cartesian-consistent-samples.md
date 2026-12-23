# RoboPlan 0.8.0 Bounded Cartesian timing with consistent samples

Status: defect confirmed by running the unmodified `timeBounded` function
body in a small standalone harness; the patch's own test has not run on a full
RoboPlan build yet; not yet submitted upstream

## Exact upstream source and dependency closure

- Repository: `https://github.com/open-planning/roboplan.git`
- Release: `0.8.0`, commit `2a6b447e648b1a3337f10cbab995cda0c0a71d55`
- Base for the local patch: that source plus the carried series 0010 through
  0020 (`patches.sha256`). It touches only `roboplan_cartesian_planning`.

## Minimal reproduction of the defect

`CartesianPathPlanner::timeBounded` samples the resolved joint path every
`dt`. The position is a straight joint-space interpolation between two
resolved samples. The velocity and acceleration come from a separate linear
blend of the finite-difference derivatives at those samples. The two describe
different motions: they differ by up to about 1e-5 rad within one `dt`.

A controller that interpolates the emitted points with quintic polynomials
(position, velocity and acceleration at both ends) divides that difference by
`dt`³. On a UR5 0.15 m straight line with the default options (0.1 m/s,
5 mm tolerance, `dt` 0.01 s) the joint jerk at constant tool speed reaches
291 rad/s³; the motion itself needs less than 1. With slow joint limits
(`acceleration_scale` 0.1) the interpolated acceleration reaches 11 times the
scaled limit.

## Impact

Any consumer that checks or limits the jerk or the interpolated acceleration
of the trajectory sees a motion far rougher than the commanded one. ManyForge
plans its on-path Stop from the running trajectory, and refuses Stops on
straight lines because of this jerk.

## Smallest patch

Between two samples, position, q' and q'' all come from the cubic Hermite
curve through both samples with the slopes `timeBounded` already computes, in
the tangent space at the span's first sample. The velocity is q' · ṡ and the
acceleration q' · s̈ + q'' · ṡ², as before. Both end samples are exact.

With these slopes, q'' of the curve runs linearly from 2q''ⱼ − q''ⱼ₊₁ to
2q''ⱼ₊₁ − q''ⱼ, and q' differs from the linear blend of the slopes by at most
⅜ · h · |q''ⱼ₊₁ − q''ⱼ|. Both hold for uneven spacing and at the run's ends.
The per-sample speed and acceleration caps therefore use these span maxima
instead of the values at the samples, so the joint limits hold on the whole
curve.

## Focused regression

`CartesianPlannerTest.BoundedModePositionsMatchTheirDerivatives` (in the
patch): at constant tool speed the quintic joint jerk stays below 20 rad/s³.
In the harness the unpatched function gives 291 and the patched one 0.5.

## Sanitizer evidence

None yet.

## Compatibility risk

Positions between samples move by about 1e-5 rad. Where a joint limit binds,
the stricter caps make the plan slightly longer: 0.1 % to 0.2 % on the lines
and 2 % on the 10 mm arc measured. Elsewhere the timing is unchanged. For
spherical and free-flyer joints the derivatives remain the first-order
tangent-space approximation they were before.

## Intended upstream contract

In Bounded mode the emitted positions, velocities and accelerations are
samples of one motion, and the joint limits hold on it between the samples.

## Removal predicate

Delete after an upstream release emits consistent Bounded samples, and both
the RoboPlan consistency test and the candidate-computer constant-speed Stop
row pass without the patch.
