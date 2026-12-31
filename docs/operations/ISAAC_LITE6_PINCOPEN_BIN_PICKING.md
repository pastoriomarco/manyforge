# Pick markers with a Lite 6 and PincOpen

PincOpen works in Mock and Isaac. ManyForge has no driver for the real gripper.
Use Mock to inspect the pick sequence on one marker. The Isaac Sim example
adds a pile, a wrist-mounted D435 and a separate perception container.
The adapter dimensions, jaw motion and effort settings have no hardware qualification.

## Long pads and TCP

Mock uses the standard pads. For Isaac, use the stage with the `long_pads.usdc` overlay. Both pads extend 30 mm.
The Scenario selects `long_pad_tcp` 30 mm along local +Z from `po_tcp`
(148.492 mm from the tool mount) as the gripper default. Pick and place
use that endpoint and attach uses the same frame. The marker grasp offset
already refers to the TCP. Do not add a second 30 mm there.

At the observation joint pose the pad tips can appear at the lower image
edge. Check that they remain clear of the projected tray before picking.
If reverting to stock, restore both pads, the stock TCP and carrier frame
references, and remove the long-pad overlay in a matching scene copy.

## Start with Mock

Use a [workbench](DEVELOPMENT_WORKBENCH.md) containing the PincOpen catalog entry. Run from the matching checkout.

```bash
./manyforge run --project examples/mock_lite6_pincopen_bin_picking.scenario
```

Check the Deployment in Composer. The controller, tool, camera and perception component should all use Mock. Apply the Deployment, then use **Prepare all** and **Enable all**. Execute the Program once. Inspect History for an observation, selection, approach, descent, closure, attachment, lift, placement and release. After the simulated part leaves the cell the arm returns clear and the next observation checks for an empty bin.

A final empty result alone does not demonstrate a transfer. Look for a successful placement and removal in that same run. Start with a fresh Mock deployment to repeat the example. Mock exercises the control sequence. It cannot measure grip force or slip.

## 1. Prepare Isaac Sim

Use the [companion scene](https://github.com/pastoriomarco/isaac_sim_custom_examples/tree/main/Scenario/ManyForge/Lite6BinPicking) with its repository layout intact. Follow its README to open the root layer, enable the bridge and simulation services, and reset the pile. ManyForge connects to an already open stage.

For two machines follow the [ROS discovery instructions](DEVELOPMENT_WORKBENCH.md#ros-and-dds). Isolate this simulation from hardware. Verify one publisher for the joint feedback and one source of camera transforms. Check that the bin and table line up with the scene and that depth returns cover the pile before considering a pick.

| Check | Expected |
| --- | --- |
| Arm and gripper inputs | `/isaac_joint_commands` and `/isaac_joint_commands_gripper` |
| Gripper command | `po_right_inner_joint` in radians |
| Feedback | `/isaac_joint_states`, including both jaws and linkage joints |
| Camera | `/image_rect`, `/depth`, `/camera_info`, aligned 1280 × 720 |
| Optical frame | `camera_color_optical_frame` at (0.06746, −0.03250, 0.02370) m relative to the flange |
| Time | RGB-D uses system time. Joint feedback uses simulation time. |

The D435 moves with the wrist. The Program moves the arm to the observation
pose before **Observe parts** captures the pile. The optical centre there is
approximately (0.301, 0, 0.525) m in the cell. Check that
the entire bin rim fits in the image and the detector masks follow the markers.

## 2. Prepare Isaac ROS on Jetson

Use an arm64 Jetson with JetPack 7.2. From the root of the matching ManyForge checkout, build the perception image with the version tag required by the component.

```bash
docker buildx build -f Dockerfile.perception-isaac-ros \
  -t "isaac-ros-perception-slim:$(cat VERSION)" --load .
```

ManyForge starts the provider graph. Leave any standalone detector or FoundationPose bringup stopped. Obtain the two FoundationPose ONNX models from NVIDIA and the detector from your own export or a verified copy. The [marker recipe](https://github.com/pastoriomarco/sdg_training_custom/tree/dev/rf-detr-seg/markers) describes generation, training and validation. Weights and TensorRT engines are separate from the Scenario.

Place these files under `/var/lib/manyforge/models` on the perception host. Check that the container user can read them.

```bash
(cd /var/lib/manyforge/models && sha256sum rfdetr-seg-medium.onnx refine_model.onnx score_model.onnx)
```

In the Jetson’s [v4 site settings](DEVELOPMENT_WORKBENCH.md#model-folders),
add `/var/lib/manyforge/models` to `model_folders`. The perception and engine
builder containers read the models at that same path. In the shell that
starts the workbench, set `MANYFORGE_DEV_SITE_SETTINGS` to the absolute path
of the settings file and unset `MANYFORGE_DEV_MODEL_ROOTS`. Restart the
workbench after changing the folders.

Check hashes against the model suppliers' records. The detector uses two overlapping 720-pixel tiles, 25 ordered classes and a 0.5 score threshold. Check label order and mesh mapping before preparing engines. Preparation can take longer on a cold cache. Inspect component status for the first failure before enabling perception.

## 3. Start the Isaac Scenario

The Isaac Program runs one pick and place, then moves the arm clear.

Start the [development workbench](DEVELOPMENT_WORKBENCH.md#first-start-and-what-to-check)
on the Jetson from the same shell as the model checks.

```bash
./scripts/compose-dev.sh start --project examples/sim_lite6_pincopen_bin_picking.scenario
./scripts/compose-dev.sh status
```

Check that status reports the requested Scenario with `"ready": true`.
On the Jetson, open Composer at **http://localhost:3000**. From another computer on the same trusted network, replace `localhost` with the Jetson’s address. Check the Isaac Deployment.
Inspect component status before enabling the components.

**Prepare** builds missing TensorRT engines. The provider reuses them when
the model digest, device and TensorRT version match. Recheck the exported
model and those three inputs after changing hardware or the image.

## 4. Check the map and first observation

In simulation, preview the planned observation move. The robot starts above the bin, clear of the table and the rim. Verify that the planned path stays clear of both. At observation, check that occupied voxels cover the pile
and align with the bin rim and table. A valid depth image alone is
insufficient. If the map stays empty, check the occupancy
monitor for dropped frames and verify transforms to both gripper jaws at
the depth timestamp. A missing link prevents the robot mask from being built.

Use only capped markers. The provider sends up to 16 detections to
FoundationPose in descending detector confidence. **Select next part**
uses the highest cell-frame Z among the returned poses. A marker higher
in the pile can fall outside those 16 detections. Check the cap label
even in an all-capped pile. The detector can mislabel a capped marker as uncapped.
Only the capped mesh defines the grasps and axis needed by this example.
Plan pick sequence tries both jaw orientations matching the marker slope,
then straight down if distinct, then −5° and +5° about the barrel axis.
An undefined heading or missing axis prevents this search.

Use **Execute** then **Run** for one simulated cycle. The Program makes
up to 16 attempts to select a marker and plan the pick from one observation.
If planning fails, **Mark part failed** tells **Select next part** to skip
that marker. A plain Reset keeps the marks. A Reset that successfully
reloads the Scene clears them.

The retry ends before the approach. If a move or grip fails, inspect the
bin and gripper before trying again.

In History, check **Observe parts** and **Select next part**.
Compare the selected part in
the Scene with the wrist image at capture time. Check cap state, axis,
depth and scale. In the last 25 mm of the
descent the pads may overlap anything in the Scene by up to 5 mm: the
selected marker, its neighbours, the map and the bin. The fingers may
not. The lift may start with that overlap. It must shrink, for the pads
and for the carried marker, until both are clear. Against the map the
depth is measured per cube, so a deep overlap can read as less than 5 mm.
These limits describe the planner's geometry and do not measure grip
force. A pad that reaches the bin presses on it.

The example tries the grip 12 mm from the marker's origin towards the cap
first, then the one 16.7 mm towards the tail.

On a stale camera, check timestamps, camera calibration and the transform at capture time. On a missed detection, inspect the masks at the tile boundary and verify the input normalization.

A frame with zero detections can produce an empty result even when markers remain. Inspect the bin independently. A selection failure with detections can also mean no usable pose was returned. Stop the Workbench before resetting Isaac. Reopen the stage and reload the Scenario before repeating the pick. The released marker can remain in the camera image and be detected again outside the bin.

## Substitute a different part

Keep one object frame and metre scale across the training geometry, simulator and pose mesh. Update the class order, mesh associations, symmetries, grasp poses, jaw opening and approach direction together. Evaluate the exported masks on unseen piles. Compare the observed pose against a settled simulated part before adding clutter. Review the swept path and clearances again for the new geometry.
