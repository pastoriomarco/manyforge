# Isaac Lite6 Trocar FoundationPose Bring-Up

This runbook covers the Lite6 trocar pick Scenario
(`examples/sim_lite6_foundationpose_trocar_pick.scenario`):

- Isaac Sim runs the Lite6/trocar USD on the simulator host.
- Isaac ROS 4.4 runs YOLOv8 + FoundationPose and publishes
  `vision_msgs/msg/Detection3DArray` on `/output`.
- ManyForge runs in the workbench container and consumes `/output` through
  the Deployment's `foundationpose_trocar` pose-source component.

Do not install ManyForge into the Isaac ROS perception container, and do not
install ManyForge into Isaac Sim. Keep the processes separate and connect them
through ROS 2/DDS.

## Network and DDS Baseline

Example topology (use your own addresses):

- Jetson Thor (ManyForge and Isaac ROS host): `192.168.1.136`
- Isaac Sim host: `192.168.1.132`
- ROS domain: `0`
- RMW: Fast DDS (`rmw_fastrtps_cpp`)

By default nothing needs to be set anywhere: ManyForge uses plain ROS
discovery (Fast DDS, domain 0, whole subnet), which also is what Isaac Sim
and the Isaac ROS container use when started with their defaults. Start
each one in a shell without ROS discovery variables.

For a restricted, production-style network
([Taking a cell to production: ROS network](DEVELOPMENT_WORKBENCH.md#taking-a-cell-to-production-ros-network)),
each participant gets its ROS settings one way:

- ManyForge on Thor: the site settings file, nothing exported in the shell
  that starts it. List the Isaac Sim host:

  ```json
  {"schema":"manyforge.site.v4","ros":{"middleware":"fast_dds","domain_id":0,"discovery":"listed_hosts","hosts":["192.168.1.132"],"interface":"eth0"}}
  ```

  Use Thor's interface toward the Isaac Sim host for `interface`.
- Isaac Sim host: the peer kit ManyForge writes for it at start-up
  (`<runtime root>/current/ros-discovery/peer-kits/192.168.1.132`, printed
  by `start`); copy it to that host and source its `ros.env.sh`
  ([peer kit](DEVELOPMENT_WORKBENCH.md#two-machines-the-peer-kit)).
- Isaac ROS 4.4 container on Thor: the profile
  `config/ros/isaac_lite6_trocar_foundationpose.env.sh` (below).

If Isaac Sim runs on the ManyForge host itself, use `this_host` instead; Isaac
Sim then needs nothing.

The container profile sets `ROS_DOMAIN_ID=0`,
`RMW_IMPLEMENTATION=rmw_fastrtps_cpp`,
`ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST` and
`ROS_STATIC_PEERS='192.168.1.136;192.168.1.132'`, and unsets stale Fast DDS
discovery-server/profile and Cyclone DDS variables. If an address changes,
override `MANYFORGE_THOR_IP` and `MANYFORGE_ISAAC_SIM_IP` before sourcing it.
Never source it in the shell that starts ManyForge: that would switch the
cell to manual discovery (the start-up line and **ROS network** in the run information show
"manual"). If the ManyForge checkout is not visible inside the container,
mount or copy the profile into it, or apply the equivalent values manually:

```bash
unset FASTRTPS_DEFAULT_PROFILES_FILE FASTDDS_DEFAULT_PROFILES_FILE
unset ROS_DISCOVERY_SERVER ROS_SUPER_CLIENT CYCLONEDDS_URI
export ROS_DOMAIN_ID=0
export RMW_IMPLEMENTATION=rmw_fastrtps_cpp
export ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST
export ROS_STATIC_PEERS='192.168.1.136;192.168.1.132'
```

This confines discovery to explicit peers and avoids subnet-wide multicast
discovery. If this is not enough on a given LAN, use the Isaac ROS Fast DDS XML
profile documented in
`isaac_ros_custom_bringup/isaac_ros_4/dds/README.md` as the fallback.

On Thor, set the receive buffer recommended for heavy Isaac ROS streams:

```bash
sudo sysctl -w net.core.rmem_max=2147483647
```

For production stability, prefer a dedicated NIC or dedicated subnet between
the simulator host and Thor. DDS isolation prevents discovery floods; it does
not change the raw bandwidth cost of RGB + depth images.

## Isaac Sim Laptop

With the default plain ROS discovery, launch Isaac Sim in a fresh shell as
is. With a restricted cell (`listed_hosts`), start ManyForge first (it writes
the peer kit), copy the kit to the laptop and source it in that shell before
launching Isaac Sim:

```bash
source ~/manyforge-peer/ros.env.sh    # restricted cell only
cd ~/isaac-sim
./isaac-sim.sh
```

Load the Lite6 trocar FoundationPose USD and keep playback stopped while
checking the graph. On every `ROS2CameraHelper` node that publishes heavy camera
data, set:

- `qosProfile`:

  ```json
  {"history":"keepLast","depth":1,"reliability":"bestEffort","durability":"volatile","deadline":0.0,"lifespan":0.0,"liveliness":"systemDefault","leaseDuration":0.0}
  ```

- `queueSize`: `1`

- `frameSkipCount`: start high enough to keep the operator network usable.
  Lower it only after the full pipeline is stable.

Apply this to the RGB image (`/image_rect`), depth image (`/depth`), and
`/camera_info` camera info helpers. For industrial cells the camera publisher
must be best-effort/sensor-data style; a reliable raw image publisher can create
retransmit storms when any reliable subscriber or graph tool attaches on a
loaded link.

Press Play only after the QoS is set (and, with a restricted cell, the peer
kit is sourced).

## Isaac ROS 4.4 Perception Container

The perception graph comes from your own Isaac ROS workspace: the
`isaac_ros_custom_bringup` package, the YOLOv8/FoundationPose models and the
trocar mesh below are not part of ManyForge.

On Thor:

```bash
export ISAAC_ROS_WS="${ISAAC_ROS_WS:-${HOME}/workspaces/isaac_ros-dev}"
cd "${ISAAC_ROS_WS}"
isaac-ros activate
```

Inside the container:

```bash
cd /workspaces/isaac_ros-dev
source /opt/ros/${ROS_DISTRO}/setup.bash
source install/setup.bash 2>/dev/null || true

# Restricted cell only (listed_hosts); skip with the default plain ROS discovery:
source /workspaces/manyforge/config/ros/isaac_lite6_trocar_foundationpose.env.sh

colcon build --packages-select isaac_ros_custom_bringup
source install/setup.bash
```

If ManyForge is mounted somewhere else in the Isaac ROS container, source the
same profile from that mount path. If it is not mounted, use the manual exports
from the Network and DDS Baseline section.

Start the perception graph:

```bash
export YOLO_MODEL_NAME=trocar_short
export MESH_FILE_PATH=${ISAAC_ROS_WS}/src/isaac_sim_custom_examples/trocar_short.obj
export TEXTURE_PATH=${ISAAC_ROS_WS}/src/isaac_sim_custom_examples/grey.png

ros2 launch isaac_ros_custom_bringup yolov8_foundationpose_isaac_sim.launch.py \
  yolov8_model_file_path:=${ISAAC_ROS_WS}/isaac_ros_assets/models/yolov8/${YOLO_MODEL_NAME}.onnx \
  yolov8_engine_file_path:=${ISAAC_ROS_WS}/isaac_ros_assets/models/yolov8/${YOLO_MODEL_NAME}.plan \
  force_engine_update:=False \
  input_binding_names:='["images"]' output_binding_names:='["output0"]' \
  num_classes:=1 confidence_threshold:=0.25 nms_threshold:=0.45 \
  mesh_file_path:=${MESH_FILE_PATH} texture_path:=${TEXTURE_PATH} \
  refine_model_file_path:=${ISAAC_ROS_WS}/isaac_ros_assets/models/foundationpose/refine_model.onnx \
  refine_engine_file_path:=${ISAAC_ROS_WS}/isaac_ros_assets/models/foundationpose/refine_trt_engine.plan \
  score_model_file_path:=${ISAAC_ROS_WS}/isaac_ros_assets/models/foundationpose/score_model.onnx \
  score_engine_file_path:=${ISAAC_ROS_WS}/isaac_ros_assets/models/foundationpose/score_trt_engine.plan \
  depth_is_float:=True launch_rviz:=False
```

Use `force_engine_update:=True` only after a TensorRT/GPU image change. Engine
builds are expensive and should not be part of normal operation.

Low-payload checks:

```bash
ros2 topic list --no-daemon --spin-time 20 -t | \
  grep -E 'image_rect|depth|camera_info|detections_output|/output'
ros2 topic info --no-daemon --spin-time 20 -v /output
ros2 topic echo /output vision_msgs/msg/Detection3DArray --once --timeout 120 \
  --qos-reliability reliable --qos-durability volatile
ros2 topic hz /output
```

Avoid `ros2 topic echo` or `ros2 topic hz` on raw image topics while diagnosing
network saturation. They add subscribers to the heavy stream and can change the
problem being measured.

The Deployment's stream budget for the FoundationPose pose (`poses/graspable`)
is 5 s. On Thor/laptop commissioning hardware FoundationPose publishes roughly
one `/output` message every 2.1–2.5 s. If `/output` is slower than the budget,
treat it as a perception performance fault rather than widening the budget.
For production, derive the budget from the qualified worst-case FoundationPose
period plus bounded scheduling jitter for the specific cell.

## ManyForge Runtime

Start from the ManyForge checkout on Thor, in a shell without ROS variables.
For a restricted cell, set the site file of the Network and DDS Baseline
section (`MANYFORGE_DEV_SITE_SETTINGS`; see
[ROS middleware and discovery](DEVELOPMENT_WORKBENCH.md#ros-and-dds)); the
start-up then prints the peer kit for the Isaac Sim host.

```bash
export MANYFORGE_ROOT="${MANYFORGE_ROOT:-${HOME}/workspaces/dev_ws/src/manyforge}"
cd "${MANYFORGE_ROOT}"
# Restricted cell only:
# export MANYFORGE_DEV_SITE_SETTINGS=/absolute/path/manyforge.site.json

./scripts/compose-dev.sh start --project examples/sim_lite6_foundationpose_trocar_pick.scenario
./scripts/compose-dev.sh status
```

A successful start reports the Scenario with `"ready": true`. Stop with
`./scripts/compose-dev.sh stop`.

The Isaac ROS `/output` publishes empty id/class, score
`0.0`, and zero covariance. The trocar deployment accepts that
(`confidence_min: 0`, see the frame contract below) as a bootstrap allowance,
not a production perception gate.

## Frame Contract

Observed Isaac ROS FoundationPose output is in `camera_color_optical_frame`.
ManyForge needs the trocar object in the Lite6 planning frame `link_base`.
The deployment's pose-source component `foundationpose_trocar` sets
`detection3d: {topic: /output, target_frame_id: link_base, fallback_frame_id:
link_base}`, and the object link in `policies.scene_pose_sources` is:

```yaml
scene_resource_id: graspable
source_id: foundationpose_trocar
source_key:
  detection3d: {class_id: "", detection_id: "", confidence_min: 0,
                max_position_variance_m2: 0.0025, selection: first}
apply_policy: before_planning
```

The `poses/graspable` stream budget (5 s) is a `policies.component_streams` row.

The ROS sidecar performs a TF lookup from `link_base` to the message frame and
transforms the pose before publishing the snapshot to Composer.

Check the TF chain before trusting motion:

```bash
ros2 run tf2_ros tf2_echo link_base camera_color_optical_frame
ros2 run tf2_ros tf2_echo universe link_base
```

Existence is not enough. Before a real pick attempt, compare the transformed
trocar pose against Isaac Sim ground truth for the trocar object. A plausible
but inaccurate camera transform will produce a plausible but wrong pick pose.

## Plan Pick Authoring And Execution

**Plan pick sequence** is a no-motion planning node. It reads the selected
detached object from the backend-authoritative scene, synthesizes bounded pick
and approach poses, and validates the planning legs before publishing its
result to the blackboard. It does not close the gripper, attach the object, or
execute an arm trajectory.

In Composer, the **Pick subtree** button opens a short form and then inserts
ordinary, editable nodes for the pick half of the workflow. The generated
nodes remain fully visible and editable; the template itself is never saved or
run.

Each generated motion has independent selectors for motion type (`joint`,
`pose`, `cartesian`), target mode (`absolute`, `relative`), and an optional
planner block (otherwise the Deployment's). Cartesian paths require the Deployment to
advertise `planning.motion.cartesian_path`. Unsupported choices are rejected
instead of silently falling back to another planner behavior.

Use a narrow contact rule only for the intended tool/object contact: on the
pick sequence's descend leg, the gripper's collision body against the picked
object. After attachment, the attach node's `touch_bodies` are the only
gripper/object collision allowance. The release from the support is a
separate rule for the object/support pair and may not be replaced by a broad
collision exemption. Preview and execution must use the same object, frames,
collision rules, scene lease, and validation path
([Collision rules](../authoring/COLLISION_RULES.md)).

Program artifacts persist joint angles and angular pose fields in radians.
Composer may display degrees for operator convenience, but it converts back to
radians before applying or saving the program.

## Current Bootstrap Limits

The current `/output` evidence from Isaac ROS 4.4 is usable for wiring but weak
for production gating:

- `header.frame_id`: `camera_color_optical_frame`
- `detections[0].id`: empty
- `results[0].hypothesis.class_id`: empty
- `results[0].hypothesis.score`: `0.0`
- `pose.covariance`: all zeros

Because of that, the Deployment uses `selection: first` and
`confidence_min: 0`. This is acceptable only while a single trocar is present
and the scene is controlled. Before industrial use, restore nonzero perception
quality signals or add a separately qualified gate that proves the selected pose
is the intended object.

The Program also sets `force_vertical_pick: true` and `min_tcp_z_m: 0.016`
on the Plan pick sequence node. This is a planner-side top-down grasp
constraint: the generated pick and approach TCP poses force the local TCP Z
axis downward while preserving the selected object's horizontal heading, and
clamp generated TCP Z above the configured floor before preview validation.

The pick planner's pose-construction order is intentional:

1. Read the selected object's backend-authoritative pose in the planning base
   frame.
1. Anchor the nominal pick point to the selected object and its top surface.
1. Compute the candidate pick TCP orientation. With `force_vertical_pick` true,
   the TCP local Z axis is forced vertical-down while preserving the object's
   horizontal heading; the object pose itself is not moved or re-oriented.
1. Apply `pick_offset_envelope` XYZ modifiers in `pick_offset_reference`.
1. Apply `min_tcp_z_m`; this happens after the reference-basis
   offset and can change the final TCP Z from the pure rotated offset.
1. Apply `approach_offset_envelope` XYZ modifiers relative to the final pick
   pose in `approach_offset_reference`.

`pick_offset_envelope` and `approach_offset_envelope` XYZ values are expressed
in their paired reference parameters: `pick_offset_reference` and
`approach_offset_reference`. This scenario currently pins both to the Lite
gripper's TCP (`type: component_frame`, frame `lite_gripper` / `tcp`): the
pick offset `[-0.015, 0.0, 0.004]` and approach offset `[0.0, 0.0, -0.08]`
are expressed in the generated pick TCP basis, not the robot's current live
TCP pose before planning. If an offset should follow the detected trocar
heading, set the corresponding reference to the object (`type:
scene_resource`, `scene_resource_id: graspable`); if it should stay fixed in
the cell, set it to `type: cell_frame` or to a `component_frame` of the
robot's base. The vertical-pick option rectifies orientation only; it does
not override the selected translation reference.

Robot Control Cartesian candidates preserve explicit frame parity. A manual
Move To preview planned in `link_base` for TCP `link_tcp` must approve and
execute with the same `base_frame`, `tcp_frame`, and `pose_goal.frame_id`.
Custom frame/TCP testing is allowed only after the frame inventory and TF chain
have been verified; do not treat a successful preview in one frame as evidence
that approval is safe in another.

The lift of the trocar has a release rule, `lift_from_ground`: the object the
gripper carries against `ground`, with `max_start_penetration_m: 0.03` while
the starting-depth check is on. It is on the pick sequence's retreat leg and on
the move that executes the lift (`retreat_after_pick`). This lets the attached
trocar start the lift in bounded contact with the support surface, but
validation still fails closed unless the lift separates that exact pair and
does not touch it again. The last move before the detach (`move_to_drop`) has
a contact rule for the same pair, `place_on_ground`, for the end of that move
only; the moves in between keep the normal clearance to the ground. Do not
replace these with a global collision exemption; only the picked-object/support
pair should have these rules.

In Composer, edit them in the **Collision rules** table of the node.
**Limit starting penetration** maps to `enforce_max_start_penetration`;
turning it off removes the starting-depth check only. Release, final
separation, and re-contact checks remain active.

If a validation refusal names a colliding pair, expand its details.
`collision_result_first_failure_pair` is the pair that failed.
`collision_result_contact_release_pair` (with
`collision_result_contact_release_violation`) is present when the release
check of a rule's pair is what failed. If the failing pair is not the picked
object and its support, for example a robot link, the release rule does not
cover that collision and must not hide it.

## Troubleshooting

If LAN/internet latency spikes only when Isaac Sim and FoundationPose are both
running, reduce raw camera rate first and verify the camera helpers use
best-effort QoS. Then verify the DDS env vars are present in all three
execution contexts.

If `ros2 topic list --no-daemon` sees `/output` but `ros2 topic echo /output`
does not, provide the type and QoS explicitly:

```bash
ros2 topic echo /output vision_msgs/msg/Detection3DArray --once --timeout 120 \
  --qos-reliability reliable --qos-durability volatile
```

If Composer reports the `graspable` pose as stale or missing, check the
perception rate before pressing Run:

```bash
ros2 topic hz /output
```

The Scenario is sized for `/output` periods up to 5 s. A 1 Hz or faster
stream stays fresh continuously. A ~0.4 Hz stream stays fresh long enough for
the before-planning pose apply step, but it is a commissioning-grade
perception rate, not a production throughput target.

If ManyForge reports `tf_lookup_failed`, the perception stream is
arriving but the `link_base <- camera_color_optical_frame` transform is missing
or not visible to the ManyForge ROS sidecar. Fix TF before running motion.

If the arm or gripper actions are missing, confirm the workbench was started
with `--project examples/sim_lite6_foundationpose_trocar_pick.scenario`.
