# Request-driven perception interface

One `EstimateInstances` goal selects one real RGB-D capture, detects once,
then returns selected instances and an authoritative final result.
`KIND_CAPTURE` is published once when the provider admits the capture so
the host can look up the camera transform before poses are ready. The
terminal result carries the matching capture identity.

Capture and pose headers always carry the original source timestamp and
optical frame. Unique internal processing timestamps never appear here.
`request_id`, `attempt`, and `provider_session` identify the action job;
`capture_epoch` and `calibration_id` identify the selected camera input.

Work budget zero means no budget: the provider poses every returned
detection up to `max_posed` and answers complete. A non-zero budget is sent
only for an opt-in best-effort observation. The parts posed
within it are the answer, `PARTIAL` when it ran out. `max_instances` bounds
the detections returned (zero = no limit); `max_posed` poses only that many
of them, best-scoring first, and returns the rest unposed (zero = all); an
answer limited by `max_posed` is complete, never `PARTIAL`. `observation` is
the host's observation number. The posed instance at row `<i>`
(its position among the result's `POSED` instances, in result order) becomes
the scene object `<component_id>.part.<observation>.<i>`.
`Detection.class_id` indexes the workpiece model's `class_names`.
Cancellation or timeout permits immediate next-goal acceptance. Native GPU
work may still be in flight when the result arrives. A zero goal
`settle_frames` selects the provider setting.

`execution_id` is an optional caller-supplied Program-run identity, encoded
as an empty string when unavailable. With prior age disabled, priors belong
to the same execution identity; without one, to the same provider session.
Age disabling never disables depth/colour gates or camera/model invalidation.

Boxes use `[x, y, width, height]` in source pixels. A space region is an
axis-aligned box in the source optical frame, in metres. Instance indices
refer to detections. An unposed instance has no usable pose: clients must
check status before reading pose values. The detector's confidence stays in
`Detection.detection_score`. A posed instance carries the flip comparison
in `Instance.score` when checked, or current detector confidence otherwise.
Mock uses its configured score. Unposed rows carry zero.
A failed comparison rejects that instance with
`pose_rejected`. A GPU failure fails the observation with `REASON_GPU_FAILURE`.
The optional posing budget starts after detection. Its expiry leaves unfinished
rows unposed with `work_budget`. When capture waits longer than the camera's
freshness interval without a valid frame, the goal fails with
`REASON_NO_FRESH_CAPTURE`. Timing fields use local elapsed milliseconds.

Rebuild both clients and providers with the changed `Instance` and action
type hashes. The N1 graph also uses `InstanceMasks` (its `failure_reason`:
0 for valid masks, else the `REASON_*` code the request fails with, today only
`REASON_GPU_FAILURE`) and the latched
`ProviderStatus` report. The provider reports `AWAITING_CAMERA` during
startup until the camera supplies its stream metadata. This report lets
the host finish Prepare and Enable. Observe remains unavailable until the
provider accepts requests and the action server is reachable.
