# Perception providers

Two providers answer `manyforge_perception_interfaces/action/EstimateInstances`.

## Mock provider (`mock/`)

The Mock lane's provider is one C++ rclcpp node, built in the ROS integration graph
(`scripts/ros/ros-integration`) so the runtime image carries it, and
registered there as this package for
`ros2 launch manyforge_perception_provider mock_provider.launch.py
namespace:=<ns> component_id:=<id> cell_frame_id:=<frame>
manager_run_root:=<dir> configuration_file:=<file>`. The execution host's
`perception` adapter starts it at Prepare (the Mock lane row's
`provider_launch`) and supervises it; `configuration_file` holds the
component's runtime configuration as canonical JSON.

- **Truth:** the configured `mock.bin_contents`, one detection per entry,
  its `score` (default 1), and `class_id` from the entry's class. Configured poses
  are in the cell frame and reported in the capture's optical frame. An entry's
  optional `pose_time_s` is waited on the job thread before it counts as
  posed (a cancel or the node's shutdown ends the wait at once). Optional seeded noise
  (`position_stddev_m` on the position, `miss_probability` per entry) is off
  unless set; the same seed and observation number give the same answer.
- **Picked parts:** at each goal the node reads the Manager scene once
  (`scene_owner_read` with the ids it produced for observation
  `observation - 1`, through `manyforge::gateway`). An entry is taken, for
  good, when its object is no longer in the component's observed set:
  attached, detached after a place, or removed from the scene (a placed part
  removed at the next run start, or the set removed by a Program Reset).
  Only objects this process produced are checked, so at a
  start nothing is. The bin is full at each process start (Prepare,
  Recover) and is never refilled otherwise (not by a Program Reset, as a
  real bin is not; Recover after a Reset refills it).
- **Answer:** another `model_id` / `model_revision` is `FAILED`
  (`model_mismatch`, aborted); no remaining entry is `VALID_EMPTY`; otherwise
  the detections best-scoring first (ties by bin order), at most
  `max_instances`, the first `max_posed` posed and the rest `NOT_ATTEMPTED`
  (`max_posed`), `COMPLETE`. A non-zero `work_budget` stops posing when it is
  spent (also in the middle of an entry's pose time, answered at the
  budget's end): `PARTIAL`, the rest `NOT_ATTEMPTED` (`work_budget`). A failed scene
  read is `FAILED` (`scene_read_failed`). Once the capture is known, the
  provider publishes `KIND_CAPTURE` before reading the scene.
- **States:** the process starts loaded and not accepting. The
  adapter's latched `<ns>/enabled` Bool turns accepting on and off, and the
  node echoes the applied state on the latched `<ns>/status`. A goal
  while not accepting, or while one is served, is rejected.
- **Threads:** callbacks take no lock: the goal callback claims the one job
  slot with a compare-exchange (a goal refused for not accepting never
  claims it), the accepted callback hands the goal to the job thread through
  an atomic wait/notify; the cancel callback sets an atomic flag and releases
  a semaphore without blocking. The job thread reads the scene, waits the
  pose times (a timed semaphore wait) and answers, holding no lock, and
  frees the slot before it sends the answer.

Tests: `test_perception_mock_backend` (backend) and
`test_perception_mock_provider_action` (the action server with a real
client, the scene read replaced at its seam).

## Isaac ROS provider (`isaac` and `real` lanes)

The Isaac ROS graph is built into the perception image
(`Dockerfile.perception-isaac-ros` at the repository root, Isaac ROS 5.1) and started by the container starter with
`ros2 launch manyforge_perception_provider isaac_ros_provider.launch.py
namespace:=<ns> component_id:=<id> configuration_file:=<file> engine_dir:=<dir>`.
Graph settings come from the component's compiled configuration, including
`workpiece_model` with its meshes, `isaac_ros`, the referenced camera's
settings, and the lane row's `engines`. Prepare builds those engines with
`manyforge_build_engines` (`<engine_dir>/<id>.plan`, kept while the model's
digest, the device and the TensorRT version match).

One `component_container_mt` in `<ns>`:

- **Detector:** per placement of the image fit (`stretch`, `center_crop`, or
  `tiles`: the overlapping squares of side = image height) Isaac ROS crop,
  resize, tensor, ImageNet normalisation, planar, reshape, then RF-DETR-Seg in
  TensorRT; the **RF-DETR-Seg decoder** (`RfDetrSegDecoderNode`,
  `rfdetr_seg_decoder.hpp`) gathers the outputs of one frame and publishes
  `native/detections` (`InstanceMasks`: per instance class, score, box and the
  mono8 mask over its tight rectangle, descending score). Two instances whose masks
  overlap by more than half of their combined area are one object, whatever
  their class or tile: the one not cut by a tile side, then the higher score,
  is kept. It ports `decode()`
  ("direct" mask mapping) and `merge_tiles()` (no join) of the NumPy reference
  `sdg_training_custom/rf-detr-seg/decode_rfdetr_seg.py`; `test_rfdetr_seg_decoder`
  checks it against outputs the reference recorded
  (`test/generate_rfdetr_seg_fixtures.py`).
- **Buffers:** Isaac ROS 5.x passes image and tensor data as CUDA-backed
  `rosidl::Buffer`s, and intra-process every subscriber receives them as
  published. The decoder and the sequencer read such data with one explicit
  device-to-host copy (`host_bytes.hpp`); camera images only at admission,
  never on every frame. A failed copy fails the matching request with
  `REASON_GPU_FAILURE` and latches nothing: the decoder publishes that frame's
  stamped `InstanceMasks` with no instances and `failure_reason` 11.
  A result the decoder cannot publish never reaches the sequencer: the request
  ends through the host's existing deadline for an unanswered provider; a
  configuration report it cannot publish leaves the decoder dropping frames
  with only its log line as explanation. Neither is retried.
- **Depth:** the camera's depth goes to the sequencer as published (RealSense
  `16UC1` millimetres, Isaac Sim `32FC1` metres); the sequencer converts it to
  metres once per request (`MetricDepth`), so between requests no graph node runs.
- **FoundationPose:** one node per workpiece mesh, each with its
  refine and score TensorRT nodes. A detector class goes to the mesh that lists
  it. Its TF output stays inside `<ns>` (the cell TF is ManyForge's).
- **Sequencer** (`InstancePoseSequencer`, `provider_model.hpp`): answers
  `EstimateInstances`. Like the Mock provider, it starts loaded and not accepting. The
  latched `<ns>/enabled` turns accepting and the camera subscriptions on and
  off, echoed on `<ns>/status`. A configuration found invalid (a graph node
  that did not load, so the construction read differs, or the decoder's
  latched report on `<ns>/native/configuration_invalid` that the engine's
  outputs do not fit the configured model) is echoed `CONFIGURATION_INVALID`
  with its reason. The request in flight fails
  (`invalid_native_detection`), every later goal is rejected, the provider
  keeps running until Prepare or Recover restarts it. While startup waits for
  camera info and depth metadata, it publishes `AWAITING_CAMERA`.
  ManyForge can then finish Prepare and Enable on Sim or Real. It warns
  until the provider is ready and holds Observe for operator resume if
  requested during that wait. Later startup errors still fault the component.
  Per goal: the next synchronised RGB-D capture (`next`, after `settle_frames`)
  is reported once as `KIND_CAPTURE` before it goes into the detector. This
  lets the host look up the camera transform at the source stamp while posing
  runs. The selected
  detections (`max_instances`) are posed best score first, at most `max_posed`
  (the rest `NOT_ATTEMPTED`, `max_posed`), each with its decoder mask through
  its mesh's node, then the **flip check** (`verification/`). The
  kept pose (or its tip/back alternative) is posed with the check's value as
  `Instance.score`. For meshes without flip check, `Instance.score` is the current
  detector confidence, including on reuse. A reused checked pose
  retains its flip-check score, including zero. This is the score used by
  `best_score` part selection. A rejected pose is unposed (`pose_rejected`).
  A failure of the check fails the request (`REASON_GPU_FAILURE`).
  A capture that waits a full camera freshness interval without a valid frame
  fails with `REASON_NO_FRESH_CAPTURE`, and the provider continues accepting
  observations. Valid frames skipped during settling restart that interval.
  The opt-in best-effort posing budget starts at detection and returns
  `PARTIAL` at expiry, with `work_budget` on unposed instances. Poses carry
  the capture header and optical frame for the host to convert.
  FoundationPose takes one frame at a time and drops frames while busy: after a
  cancelled job, an estimate for the same node waits until that node's
  earlier output arrives. The action is offered once a ListNodes read finds
  every node of the graph constructed.

The sequencer's mutually exclusive group owns goals and the active capture.
When verification is enabled, one worker per sequencer owns depth upload and
the CUDA check. It reuses the loaded depth across instances of one capture.
A ROS executor event delivers the result. A cancelled stamp releases its
mesh without publishing a pose for another observation. Only one check runs
at a time. The next pair stays in the normal input slots until completion.

Tests: `test_provider_model` (goal handling: budgets, `max_posed`, class to
mesh, held estimates, flip-check outcomes), `test_native_translation`,
`test_rfdetr_seg_decoder`, `test_rfdetr_seg_decoder_node` (the decoder component
with tensors in a non-CPU buffer backend, intra-process), `test_gpu_buffers` (CUDA
buffers as Isaac ROS 5.x allocates them, through the decoder and the translation;
needs a CUDA device), `test_isaac_ros_provider_launch` (the graph from a
configuration), `test_action_contract.py` (the real sequencer with decoder and
FoundationPose stand-ins and a CPU flip-check test backend), plus
`verification/`'s own tests.
