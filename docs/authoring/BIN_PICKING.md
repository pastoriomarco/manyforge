# Bin picking

A bin-picking Program observes the parts in a bin through a **perception
component**, picks them one at a time, and ends when the bin is empty. It uses
three ordinary nodes (Observe parts, Select next part, Mark part failed) wired
with Sequence, Fallback, Retry and Repeat around your own pick and place. The
[bin-picking template](#the-bin-picking-template) ships that wiring.

Try it on Mock: Load `examples/mock_lite6_bin_pick_parts.scenario` and
Execute the Program. The Lite 6 picks six markers out of a tray and
the Program ends with success when the bin is empty.

## Reading a blocked pick

When planning fails, inspect the first named blocking pair in search order.
The ghost can represent a rejected target or an intermediate sample along
the approach or descent. The robot did not execute that pose. An overlap
in millimetres describes the collision shapes at that sample. The peak over
the path, force at the jaws and an appropriate contact limit cannot be
inferred from that one value. A clearance failure can occur before contact.

## Fixed camera and hand-eye calibration

A camera is either fixed in the cell or carried by the robot. A **fixed
camera** is a root component with its own `root_pose_in_cell`, as `bin_camera`
in the Mock example. It needs no robot and no calibration run to observe
parts: perception only needs its cell-to-camera-optical transform. The
**hand-eye calibration** below is the workflow for a camera mounted on the
robot (for example on the D435 bracket). It measures the camera attachment
pose relative to the flange, so it needs a robot and a non-Mock camera.

### Hand-eye calibration

Use an enabled non-Mock camera with a colour stream. The camera action starts
one calibration session per workbench and gives its container a loopback
port. Keep the panel open and the camera configuration unchanged across
the following Loads so the session survives.

1. In Components choose **Start hand-eye calibration** on the camera. Enter
   the measured ChArUco board dimensions, dictionary, setup and frame names.
   Use the camera seat as the mount parent on the D435 bracket. Use the
   optical frame from the colour image and the robot's base and flange frames.
2. With the board visible, check the seed view.
   Preview the planned flange poses in the robot base and keep suitable
   poses for the calibration and held-out validation sets. Derive a separate
   Scenario at a new project path.
   Derivation uses the Applied Deployment and leaves the current Draft alone.
3. Load that Scenario normally. Create the Program run, link its run ID in
   the calibration panel, then release the motion group using the ordinary
   Program controls. The panel never releases motion. The camera captures
   samples at the Program’s still poses. The panel updates with each capture
   and when the solver starts or finishes.
4. After the run ends, review the samples, solve and check the held-out
   residuals. For a touch check, select the mounted gripper TCP, jog it to
   the indicated board corner and press **Record touch**. This queries the
   live tool frame relative to the robot base through the read-only
   `frame_pose` query. The query checks the Program binding, robot target,
   tool frame and base. Stale state or a refusal leaves the touch unchanged.
   Each recorded residual is the measured TCP
   position minus the predicted corner position, in metres.
5. Reload the original Scenario. Stage the accepted camera attachment pose
   and calibration record together, review the Deployment Draft, then Apply
   and Save normally. On the D435 bracket this edits the seat-to-camera
   attachment. The bracket flange and gripper keep their existing placements.
   Changing the camera placement clears affected observations. End hand-eye calibration
   from Components when finished if the camera was retained. End also
   cancels a start that is still waiting for the calibration service. Closing
   the panel closes the active session.

## The perception component

A perception component (component kind `perception`, model
`manyforge.perception`) finds parts from a workpiece model and reports
their poses. Its Deployment row names its lane and configuration.

```json
{
  "component_id": "bin_perception",
  "component_profile_id": "manyforge.perception",
  "lane": "mock",
  "configuration": {
    "runtime_kind": "perception",
    "runtime_configuration": {
      "camera": {"component_id": "bin_camera"},
      "workpiece_model": {
        "model_id": "giotto_marker_capped",
        "model_revision": "1.0.0",
        "class_names": ["giotto_marker"],
        "meshes": [{
          "mesh_id": "giotto_marker_capped",
          "class_names": ["giotto_marker"],
          "mesh_resource_uri": "../../manyforge_example_models/models/markers/marker_capped.obj",
          "symmetry": {"continuous_axes": ["x"], "discrete_rotations_xyzw": [[0, 0, 0, 1]]}
        }]
      },
      "order_policy": "highest_first",
      "max_instances": 16,
      "failed_mark_match_tolerance_m": 0.01,
      "mock": {"bin_contents": [
        {"class_name": "giotto_marker",
         "pose_in_cell": {"position_m": [0.25, -0.0875, 0.0075], "orientation_xyzw": [0, 0, 0.0349, 0.9994]}}
      ]}
    }
  },
  "target_settings": {}
}
```

It has no model source and no root pose. Its one command target is
`perception`: the perception nodes name the component with
`target: {component_id: bin_perception, command_target_id: perception}`.

| Setting | Meaning |
| --- | --- |
| `camera` (required) | `{component_id}` identifies the camera on the same lane. The host transforms poses from that camera's optical frame into the cell frame at capture time. The Mock camera is passive. |
| `workpiece_model.model_id`, `.model_revision` | 1 to 256 characters each. The provider checks both on every request. |
| `workpiece_model.class_names` | 1 to 64 distinct detector class names in detector order. |
| `workpiece_model.meshes` | 1 to 16 mesh rows. Each row has a unique `mesh_id` and lists the classes that use it in `class_names`. Assign each detector class to exactly one mesh. |
| `meshes[].mesh_resource_uri` | Path relative to the Scenario folder, or an absolute path inside an allowed folder, up to 4,096 characters. Apply captures the mesh by content digest. An observed part uses the mesh for its detector class. |
| `meshes[].symmetry` | `continuous_axes` lists any of `x`, `y`, `z` and may be empty. `discrete_rotations_xyzw` lists 1 to 64 quaternions, including the identity. |
| `meshes[].grasp_set` (optional) | 1 to 64 grasps. Each has `tcp_pose_in_part`, an `approach_direction` in the part frame and a `tool_kind` of `fingers` or `suction`. Only a fingers grasp accepts `width_m`. |
| `meshes[].flip_check` (optional) | Isaac and Real can verify the pose against the captured depth. Set `accept_score` from 0 to 1 and optionally an alternate rotation `ambiguity` with `axis`, `angle_deg` and `point` in the part frame. A rejected pose stays unposed. |
| `order_policy` (required) | `highest_first` offers the greatest cell-frame Z first. `best_score` offers the greatest reported part score first. Ties go by object id. |
| `max_instances` (required) | 1 to 128: the most parts one observation can hold. |
| `failed_mark_match_tolerance_m` (required) | More than 0, at most 1 m: how close a part of a new observation must be to a failed part to keep its failed mark. |
| `observe_time_limit_s` (optional) | How long the component waits for its provider's answer to one observation before it treats the provider as no longer answering. 1 to 600 s, default 120 s. This deadline detects a provider that stopped answering. The optional best-effort budget controls posing. |
| `max_posed_per_observation` (optional) | 1 to `max_instances`: the provider poses only this many best-scoring detections and answers completely for them, so the result is the same on any machine. Omitted: every detection is posed. Detections without a pose are not parts. |
| `reuse_policy` (optional) | `none` (default), `refine` or `reuse_and_refine`. Isaac and Real can refine or reuse poses from the same view. |
| `warm_start` | Required when reuse is enabled. Sets the reuse limit, depth and colour change thresholds, refinement motion limits, and optional prior matching and age limits. |
| `isaac_ros` (Isaac and Real only) | Required on those lanes. Configures the detector, FoundationPose and optional capture settling and flip-check depth tolerance. |
| `mock` (Mock lane only) | Required on the Mock lane, refused on any other. |
| `.bin_contents` | 0 to 1,024 rows for the parts in the Mock bin. Each has a `class_name` from the model and a `pose_in_cell: {position_m, orientation_xyzw}`. Optional `score` is 0 to 1 (default 1), and optional `pose_time_s` is 0 to 600 s (default 0). |
| `.noise` (optional) | `{seed, position_stddev_m, miss_probability}`: seeded position noise (0 to 0.1 m) and missed detections (probability 0 to 1). Omitted: off. The same seed gives the same answers. |

Apply refuses a configuration that breaks these rules with
`perception_configuration_invalid` (the details name the component and the
field).

A Real D435 or D405 camera takes an optional serial number (the one on its
label): without it, the only RealSense camera on the host is used. See
[Connect a RealSense camera](../operations/REAL_ROBOT_SETUP.md#connect-a-realsense-camera).
An Isaac camera requires
absolute topic names for its colour and depth images and their camera info.
The compiler resolves the perception component's camera binding on every
lane. A Program can observe parts without a robot controller. Use a
separate camera component and bind it with `camera`.
A cell without a robot still needs a valid cell-to-camera-optical transform:
give the camera a root pose in the cell (or attach it to a component that has
one). The cell publishes that transform for a camera with no robot controller,
and the provider needs it to report poses in the cell frame. Picking those
parts and calibrating a camera on a robot are separate and do need a robot.
Replace any legacy `private_stream` perception input with that binding and
start the provider through the component's Prepare action.

For Isaac and Real, `isaac_ros.detector` specifies the model URI, input width
and height, score threshold, and an image fit. Both input dimensions must be
multiples of four. The default `kind: instance_masks` supports `center_crop`,
`stretch` and `tiles`. Use a square input and `letterbox` for `kind: boxes`.
`isaac_ros.foundationpose` requires the refine and score model URIs and
accepts `refine_iterations` (default 3). The Isaac ROS provider runs on
both Isaac and Real. Its RF-DETR segmentation path supplies class indices
and masks. FoundationPose uses the assigned mesh for each class. Prepare
loads the model and builds any missing TensorRT engines. Cached engines
are reused when the model digest, device and TensorRT version match.

The provider reports the synchronized RGB-D capture before pose estimation.
The host can resolve the camera transform at the capture's source timestamp
while estimation runs. A posed result must match that capture and the
currently bound optical frame. When capture feedback is absent, the host
uses the result's capture header for lookup. An unavailable transform,
mismatched capture or incorrect frame yields `pose_not_in_cell_frame`. Mock supplies the same
capture and frame information for its configured poses.

With warm start enabled, set `max_reuse`, `refine_max_translation_m` and
`refine_max_rotation_deg`. The depth gate uses `unchanged_tol_m`,
`unchanged_max_fraction`, `small_change_max_fraction` and
`small_change_max_m`. The colour gate uses `colour_tol`,
`colour_unchanged_max_fraction` and `colour_small_change_max_fraction`.
Each unchanged fraction must be at most its small-change fraction. Matching
defaults are `crop_side: 64`, `prior_iou: 0.85`, `prior_center_px: 4`,
`prior_size_ratio: 0.05`, `prior_age_enabled: true` and `prior_max_age_s: 30`.

For a mesh with flip checking, the reported part score is the accepted pose's
check score. Reuse preserves that score, including zero. For a mesh without
flip checking, the score is the current detection confidence, including on
reuse. The pose cap ranks detections by detector confidence before posing.
Select next part uses the reported part score after posing.

Plan pick sequence uses the selected mesh's grasp set when the part comes
from an observation and that mesh has a grasp set. It combines the grasps
with the mesh's symmetry. The authored tool kind and finger width do not
select the active gripper or set its command.
With `force_vertical_pick`, the default grasp points down and the planner
ignores pick and approach rotation offset ranges. A modeled grasp keeps its
own orientation. By default continuous symmetry samples rolls at `rotation_step_deg`.

For a round part with a single continuous symmetry axis, set
`synthesis.vertical_plane` on **Plan pick sequence**. For example,

```yaml
vertical_plane:
  include_straight_down: true
  max_roll_deg: 10.0
  roll_step_deg: 5.0
```

The planner tries each modeled grasp in the vertical plane along the part,
matching its slope. It then tries straight down at the same grasp station
if enabled and distinct, then −5°, +5°, −10° and +10° around the part axis.
Set the maximum to zero to disable roll. Use a positive step. Only whole
steps up to the maximum (at most 180°) are used. A half turn counts once.
The candidate limit still includes all grasp and offset combinations.
Use zero rotation offsets to keep the specified orientations and an approach
offset along the grasp approach frame to follow the selected direction.

Missing or multiple axes, an upright axis with no heading, or an approach
parallel to the axis give `pick_vertical_plane_axis_undefined`. Place retains
its authored destination. Existing Programs omit this setting.

### Align a relative reference

In **Move to pose** or **Follow Cartesian path**, choose **Relative** and
select a reference. Under **Reference alignment**, choose the local length
axis (X or Y) and **Match slope** or **Straight down**. For a part whose
length follows X, this example uses one fixed roll of −5°.

```yaml
target_reference:
  type: runtime_object
  runtime_object_id: selected_part
  vertical_alignment:
    axis: x
    mode: slope_matched
    roll_deg: -5.0
```

ManyForge keeps the origin and uses the robot base as the vertical reference.
**Match slope** keeps the length direction and turns local Z as close to up
as possible. **Straight down** first levels the length direction while
keeping its heading. Both apply the optional right-handed roll about the
resulting length axis. An upright axis has no heading and the move fails
with `motion_reference_axis_upright`.

This changes the basis for offsets. The goal orientation still sets the TCP
orientation within that basis. To point TCP Z down with a level basis, use
a 180° local X rotation and zero roll. When you supply `offset_reference`,
that reference sets the axes and `target_reference` sets the origin. Both
references must resolve. Choose **As authored** to remove alignment.

The same setting is available for the pick and approach offset references.
It turns the offset axes only. The candidate TCP already defines its own
axes and rejects this option with `pick_offset_candidate_alignment`.
Use `synthesis.vertical_plane` above to try multiple grasp angles.

Manual **Move To** uses the captured frame or object for its preview.
Changing the source clears the alignment. Copying a preview to a relative
pose node keeps the setting, so the Program resolves it again at execution.

**States.** Prepare starts the component's provider process, which loads the
workpiece model once and reports its status before Prepare finishes. Enable
starts it accepting requests (`enabled`). Disable stops requests and keeps
the process loaded (`prepared`). A provider that finds an invalid configuration
returns `perception_configuration_invalid` on Prepare or Enable. The
component fault is `fault_perception_configuration_invalid`. On Sim and Real, the provider can report
`AWAITING_CAMERA` while it waits for camera information and depth metadata.
Load, Prepare and Enable can then finish. The provider continues starting
and the warning clears automatically when it is ready. A model or
configuration error discovered during startup still faults the component.

If **Observe parts** reaches an enabled component still waiting for startup,
`perception_camera_unavailable` holds the node before admission. It writes
no outcome. Its execution groups stop (all groups for an ungrouped node).
Restore the streams, wait for the warning to clear and resume the Program.

Observe parts requires an enabled component. Provider exit raises
`fault_process_exited` and fails the observation with `provider_exited`.
A stale colour or depth stream gives `observation_failed` with reason
`failed` and provider reason `NO_FRESH_CAPTURE` (5). An observation uses
the camera's `stream_budget_s` to wait for a valid capture. Each valid
frame skipped during settling restarts that wait. A stream that is stale
at the Observe time limit gives the same error. A stale stream leaves the
component available for another observation.
If the stream is fresh but the provider misses the limit, the component
reports `fault_provider_not_answering`. Use Recover to restart it.

If process retirement fails, the component keeps its process handle and
latches `component_process_stop_failed` with the available diagnostics.
Explicit Recover retries retirement before starting a replacement. If
retirement failed during Apply, the installed component set stays in place.
Components already retired are `not_prepared`, and the component whose stop
failed is faulted.

**Mock lane.** The Mock provider answers from `mock.bin_contents`. The bin is
full each time the provider starts (Prepare, Recover); a Program Reset does
not refill it, as a real bin is not refilled. A part leaves the Mock bin once
the Program has taken it: attached to the gripper, or detached after a place.

## Observed parts in the Scene

Every observation that succeeds replaces the component's **observed parts**
in the Scene, in one change: the parts of the previous observation are
removed and every posed part is added at its pose with the mesh for its class. Planning and collision checking see them like any Scene object, so
parts you do not pick stay in the Scene as obstacles until the next
observation.

- A part's id is `<component>.part.<observation>.<index>`, for example
  `bin_perception.part.3.0`. The ids are not Program scene resources: the
  Program passes them on through a blackboard key.
- Attaching a part (Attach carried object) takes it out of the observed
  parts: a later observation never replaces it. After it is detached it is an
  ordinary Scene object; Remove scene object removes it.
- A run start and a plain Reset keep observed parts. A Reset that reloads the
  Scene removes them and clears failed marks. The observed set also clears on
  an Apply that removes the perception component or changes its compiled settings.
  Changing the camera placement also clears the set, including when a
  parent mount moves the camera.
- Observation numbers continue from the highest number in the Scene, so a new
  observation never reuses an id that is still there.

## The nodes

All three nodes are in the **perception** category, name their component with
`target`, and stop the look-ahead (timing `stop_here`).

### Observe parts (`perception.observe_parts`)

Asks the component for one observation and makes the posed parts the
component's observed parts. Then it writes the outcome to `outcome_key`:
`observed` (at least one part was posed), `empty` (nothing was detected) or
`nothing_recognised` (detections were found but none could be posed).

| Parameter | Meaning |
| --- | --- |
| `target` (required) | The perception component's command target. |
| `outcome_key` (required) | A `string` blackboard key for the outcome. |
| `best_effort` (optional, default `false`) | Opt-in best-effort observation (below). |
| `best_effort_budget_s` | 1 to 600 s; required when `best_effort` is true and allowed only then. |

The observation is all or nothing. When the provider rejects, cancels or
fails the request, gives a pose outside the cell frame, stops answering, or
the Scene refuses the new parts, the node fails with `observation_failed` and
neither the part list nor the Scene changes. A failed observation is never
`empty`.

By default the observation is **complete**. The provider attempts pose
estimation for every returned detection, or for the
`max_posed_per_observation` best ones, and answers when it finishes. With **best effort**, the provider gets
`best_effort_budget_s` for posing after detection. The parts it posed within
that budget count as the observation. Detections without poses stay out of
the Scene. Without best
effort, an answer that is not complete fails the node (`observation_failed`,
reason `failed`).

A part that failed keeps its failed mark when the new observation has a part
at the same place (each failed part matches at most one new part, within
`failed_mark_match_tolerance_m`).

A Stop, a Reset or the tree ending the node before the new parts are sent to
the Scene cancels the observation (`interrupted`); after that, the node waits
for the real result.

### Select next part (`perception.select_next_part`)

Takes the next part of the component's latest observation, in the
component's `order_policy`, and writes it:

| Parameter | Written value |
| --- | --- |
| `target` (required) | The perception component's command target. |
| `part_key` (required) | A `scene_resource` key: the part's Scene object id. Pass it to the pick and place nodes. |
| `part_pose_key` (required) | A `stored_pose` key: the part's pose in the cell frame. |
| `part_class_key` (optional) | A `string` key: the part's class. Omitted: not written. |
| `part_score_key` (optional) | A `float64` key: the reported part score used by `best_score`. Omitted: not written. |

The 3D viewer outlines the selected part in magenta through the occupancy
map so you can check the target before the approach.

All values come from the same observation. A part that was selected or marked
failed is not offered again until the next observation. With no part left the
node fails with `no_part_pickable`; its details give the reason:

| Reason | Meaning |
| --- | --- |
| `empty` | The latest observation detected nothing. |
| `nothing_recognised` | The latest observation detected parts but posed none. |
| `all_parts_tried` | Every part of the latest observation was selected or marked failed. |
| `not_observed` | No Observe parts has succeeded in this run. |

### Mark part failed (`perception.mark_part_failed`)

Marks the part in `part_key` (a `scene_resource` key, usually Select next
part's) failed, so Select next part skips it, also after a new observation
that has a part at the same place. It fails with `part_not_listed` when the
part is not in the latest observation. Put it on the failure branch of the
pick; the reason the pick failed is in the pick's own failure.

**Stops during the pick.** A Stop that does not hold the pick (a rule's
`fail_node` Stop) fails it, so the failure branch runs and the part is marked
failed. A Halt and the Stops that hold the pick (an operator Stop, Stop all,
a Stop node, a rule's hold) mark nothing.

Automatic motion retry is separate from the template's Retry. For an eligible
collision Stop on a nominal motion, an available motion retry closes the
stopped operation and replans from the stopped state before the attempt can
fail into the pick branch.

## The bin-picking template

`examples/bin_pick_parts.program.yaml` (and the Program of
`examples/mock_lite6_bin_pick_parts.scenario`) is the template:

```text
Fallback  bin_picking_until_empty
├ Repeat (no limit)  bin_picking
│ └ Sequence  pick_cycle
│   ├ Observe parts  observe_parts               → bin_pick.observation
│   └ Retry (3 attempts)  try_parts
│     └ Sequence  try_next_part
│       ├ Select next part  select_next_part     → bin_pick.part, bin_pick.part_pose
│       └ Fallback  pick_or_mark_failed
│         ├ Sequence  pick_and_place             (your pick and place)
│         │ ├ Sequence  pick_part                (Plan pick sequence, approach, descend, close, attach, retreat)
│         │ ├ Sequence  place_part               (Plan place sequence, approach, descend, open, detach, retreat)
│         │ ├ Remove scene object  part_leaves_cell
│         │ └ Move to joint target  return_clear
│         └ Sequence  part_failed
│           ├ Mark part failed  mark_part_failed
│           └ Check condition (false)  fail
└ Check value  bin_is_empty: bin_pick.observation == empty
```

How it runs:

1. **Observe parts** observes the bin.
2. **Select next part** takes the next part. **Pick and place** picks it
   (Plan pick sequence reads the part from `bin_pick.part`), places it and
   removes it from the Scene, as it leaves the cell; then the arm returns
   clear of the bin. A success ends the Retry, and Repeat observes again.
3. When the pick or place fails, **Mark part failed** marks the part and
   **Check condition (false)** fails the attempt, so the Retry selects the
   next part. Plan pick sequence uses `no_feasible_plan_policy:
   condition_failure`, so a part that cannot be reached is marked instead of
   pausing the run.
4. When Select next part finds no part left, the Retry fails after its
   attempts, which ends the Repeat. The last Fallback child then checks the
   latest outcome: `empty` ends the Program with **success**. Parts left that
   could not be picked (or `nothing_recognised`) end it with **failure**; the
   run's failure shows Select next part's `no_part_pickable` and its reason.

The pick and place templates use **Move to pose** with **Linear** motion for
descent and retreat. Both sequences descend to `pick_pose` in their own plan
and retreat to `retreat_pose`. Existing Programs can still use **Follow Cartesian
path** with the plan’s `descend_path` and `retreat_path`.

Pass the selected part's `scene_resource` key directly to Plan pick sequence
and Plan place sequence. The key can hold an object created at runtime. If the
referenced object has since been removed, planning can report
`program_scene_resource_missing` with the object id.

**Customize it** for your cell:

- **Pick and place.** Replace or edit `pick_and_place` with your own pick and
  place: it reads the part from `bin_pick.part` (Scene object) or
  `bin_pick.part_pose` (cell-frame pose). Add checks (for example a grasp
  check) inside it: any failure marks the part. Keep Remove scene object when
  the part leaves the cell; leave it out when the part stays in the Scene.
- **Retry attempts.** `try_parts` allows 3 attempts: up to 3 picks in a row
  may fail before the Program gives up on the observation. A success starts
  the count again after the next observation.
- **Targets.** Set `target` of the three perception nodes to your perception
  component, and the pick and place targets to your robot and gripper.
- **Best effort.** Check `best_effort` on Observe parts and set its budget to
  accept a partial observation.

## Error codes

| Code | Node | Details |
| --- | --- | --- |
| `observation_failed` | Observe parts | `reason`: `rejected`, `cancelled` or `failed` (the provider's answer), `pose_not_in_cell_frame`, `observed_set_commit_refused` (with the Scene's own error), `provider_not_answering`, `provider_exited` |
| `component_not_enabled` | Observe parts | The perception component is not enabled. |
| `no_part_pickable` | Select next part | `reason`: `empty`, `nothing_recognised`, `all_parts_tried`, `not_observed` |
| `part_not_listed` | Mark part failed | `part_key`: the part that is not in the latest observation |
| `perception_configuration_invalid` | Apply, Prepare or Enable | The component and the configuration problem. |
| `component_process_stop_failed` | Component retirement | The component and available process diagnostics. |
