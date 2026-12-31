# Pick markers from a bin with a Lite 6 and PincOpen

A simulated Lite 6 looks into a bin with a wrist camera, finds the markers, and
picks and places one. You can also try the pick sequence
[in Mock](#try-it-in-mock-first), without Isaac Sim, a Jetson or any models.

PincOpen works in Mock and Isaac. ManyForge has no driver for the real gripper.

## What you need

| Machine | Runs | Requirements |
| --- | --- | --- |
| PC | Isaac Sim with the robot, camera and pile | Isaac Sim 5.1, a GPU that can run it, Git |
| Jetson | ManyForge, and the perception container with RF-DETR-Seg and FoundationPose | JetPack 7.2, the [Workbench prerequisites](DEVELOPMENT_WORKBENCH.md#prerequisites) |

Tested with a Jetson AGX Thor. Both machines must be on the same trusted
network, and the network must pass multicast. Keep real robots off this ROS
domain: the example uses domain 42 on both machines.

## 1. Get ManyForge and build the perception image (Jetson)

```bash
git clone --branch v0.5.1 https://github.com/pastoriomarco/manyforge.git
cd manyforge
./scripts/compose-dev.sh pull
docker buildx build -f Dockerfile.perception-isaac-ros \
  -t "isaac-ros-perception-slim:$(cat VERSION)" --load .
```

`docker image ls isaac-ros-perception-slim` must list the tag `0.5.1`.

## 2. Download the three models (Jetson)

```bash
sudo mkdir -p /var/lib/manyforge/models
sudo chown "$USER" /var/lib/manyforge/models
cd /var/lib/manyforge/models
wget -O rfdetr-seg-medium.onnx https://huggingface.co/pastoriomarco/rf-detr-seg-medium-markers/resolve/main/rfdetr-seg-medium.onnx
wget -O refine_model.onnx https://api.ngc.nvidia.com/v2/models/nvidia/isaac/foundationpose/versions/1.0.1_onnx/files/refine_model.onnx
wget -O score_model.onnx https://api.ngc.nvidia.com/v2/models/nvidia/isaac/foundationpose/versions/1.0.1_onnx/files/score_model.onnx
sha256sum -c - <<'SUMS'
a8d22a5dbb668b9dae62487620bfd0cc4762292fad88fe9b6207de5d99ca5d65  rfdetr-seg-medium.onnx
dcc695a19c4bcfe5e1d909a22d8f652d8ec8bab1e19bd1544c6b45f2d3595cf7  refine_model.onnx
0bf1026c0db7320ebf9a548ecf0d3c810c8dbd377948630bd3e5af1d49440503  score_model.onnx
SUMS
```

All three lines must end with `OK`.

- [RF-DETR-Seg Medium for markers](https://huggingface.co/pastoriomarco/rf-detr-seg-medium-markers)
  finds the markers in the image.
- The refine and score models belong to FoundationPose, which finds the
  position of each marker. They come from NVIDIA; see the
  [Isaac ROS FoundationPose page](https://nvidia-isaac-ros.github.io/v/release-5.1/repositories_and_packages/isaac_ros_pose_estimation/isaac_ros_foundationpose/index.html)
  and its licence.

## 3. Tell ManyForge where the models are (Jetson)

Create the site settings file. If you already have one, add `model_folders` to
it instead.

```bash
mkdir -p ~/manyforge-site
cat > ~/manyforge-site/site.json <<'JSON'
{"schema":"manyforge.site.v4","model_folders":["/var/lib/manyforge/models"]}
JSON
```

## 4. Start Isaac Sim (PC)

```bash
git clone https://github.com/pastoriomarco/isaac_sim_custom_examples.git
export ROS_DISTRO=jazzy ROS_DOMAIN_ID=42 RMW_IMPLEMENTATION=rmw_fastrtps_cpp
export ROS_AUTOMATIC_DISCOVERY_RANGE=SUBNET FASTDDS_BUILTIN_TRANSPORTS=UDPv4
export LD_LIBRARY_PATH="$HOME/isaac-sim/exts/isaacsim.ros2.bridge/jazzy/lib"
~/isaac-sim/isaac-sim.sh --enable isaacsim.ros2.sim_control
```

Change `~/isaac-sim` if Isaac Sim is installed elsewhere. Use a terminal
without another ROS setup sourced.

1. Open `isaac_sim_custom_examples/Scenario/ManyForge/Lite6BinPicking/lite6_pincopen_bin_picking.usda`.
   Leave the repository's folders as they are: the scene uses files from
   several of them.
2. Press **Play** and wait for the markers to settle. Leave it playing.

## 5. Start ManyForge (Jetson)

From the `manyforge` folder:

```bash
unset MANYFORGE_DEV_MODEL_ROOTS
export MANYFORGE_DEV_SITE_SETTINGS="$HOME/manyforge-site/site.json"
export ROS_DOMAIN_ID=42 RMW_IMPLEMENTATION=rmw_fastrtps_cpp
export ROS_AUTOMATIC_DISCOVERY_RANGE=SUBNET FASTDDS_BUILTIN_TRANSPORTS=UDPv4
./scripts/compose-dev.sh start --project examples/sim_lite6_pincopen_bin_picking.scenario
```

The first start compiles ManyForge and takes much longer than later ones. It
ends with `"ready": true` and the page address.

Open **http://localhost:3000** on the Jetson, or replace `localhost` with the
Jetson's address from another computer.

## 6. Pick a marker

1. Press **Prepare all**. The first time, this also builds the TensorRT engines
   for the three models, which takes several minutes. Later starts reuse them.
2. Press **Enable all**.
3. Press **Execute**, then **Run**.

The arm moves above the bin and **Observe parts** takes a picture. ManyForge
then selects a marker, plans the pick, lifts the marker, places it outside the
bin and moves the arm clear. The Program does this once.

If planning fails for a marker, the Program marks it as failed and tries
another one, up to 16 times, from the same picture. If a move or the grip
fails, look at the bin and the gripper before trying again.

## Repeat the example

1. In ManyForge, let the Program end or stop it, then run
   `./scripts/compose-dev.sh stop`.
2. In Isaac Sim, press **Stop**, open the scene again without saving it, and
   press **Play**.
3. Start ManyForge again as in step 5.

The placed marker stays in the scene. Without this reset, the camera can see it
outside the bin and select it again.

## If something doesn't work

| What you see | What to check |
| --- | --- |
| Load or Prepare waits for the robot or the camera | Isaac Sim must be playing, with the same `ROS_DOMAIN_ID` on both machines. On the Jetson, `docker exec manyforge-development-workbench bash -c 'source /opt/ros/lyrical/setup.bash; ros2 topic list --no-daemon'` must list `/isaac_joint_states`, `/image_rect` and `/depth`. If it doesn't, the network may block multicast: see [ROS middleware and discovery](DEVELOPMENT_WORKBENCH.md#ros-and-dds). |
| The perception component can't start | The image from step 1 has the tag `0.5.1`, the model folder is in the site settings, and ManyForge was restarted after that change. |
| No markers found | The whole bin rim is in the camera image, and Isaac Sim's pile is in the bin. An empty result doesn't prove that the bin is empty. |
| Markers are found but none is selected | FoundationPose returned no usable pose, or every marker was marked as failed. A plain Reset keeps those marks; a Reset that reloads the Scene clears them. |
| The occupancy map stays empty | The component status shows dropped camera frames, or the transforms of both gripper jaws are missing. |
| Every pick fails to plan | In History, open the failed plan and press **Show pose** to see what touches what. |

## Try it in Mock first

Mock needs neither Isaac Sim nor the models. It runs on any machine that runs
ManyForge, and picks one marker with the standard pads.

```bash
./scripts/compose-dev.sh start --project examples/mock_lite6_pincopen_bin_picking.scenario
```

Press **Prepare all**, **Enable all**, **Execute**, then **Run**. The Program
ends when it finds the bin empty. In History, check that the marker was placed
in that same run. Mock shows the sequence, not grip force or slip.

## How the example works

### Camera and detection

| Topic or frame | Content |
| --- | --- |
| `/isaac_joint_commands`, `/isaac_joint_commands_gripper` | Arm and gripper commands. The gripper joint is `po_right_inner_joint`, in radians. |
| `/isaac_joint_states` | Measured joints of the arm, both jaws and the linkage, in simulation time |
| `/image_rect`, `/depth`, `/camera_info` | Aligned 1280 × 720 images, in system time |
| `camera_color_optical_frame` | (0.06746, −0.03250, 0.02370) m from the flange |

The D435 moves with the wrist, so the Program moves the arm to the observation
pose first. The optical centre is then at about (0.301, 0, 0.525) m in the cell.
The pad tips can appear at the lower edge of the picture.

The detector covers the image with two overlapping 720-pixel tiles and keeps
detections with a score of at least 0.5. FoundationPose gets the 16 with the
highest score. **Select next part** takes the highest marker among those 16, so
a marker higher in the pile can be left out.

The scene has only capped markers, and the grasps are defined for those. The
detector sometimes labels a capped marker as uncapped.

### Pads and TCP

The Isaac scene and Scenario use pads that are 30 mm longer than the standard
ones. The TCP `long_pad_tcp` is 148.492 mm from the tool mount, which already
includes the 30 mm. To go back to the standard pads, change the pads, the TCP
and the Scene's pad overlay together.

### Picking

- **Direction:** Plan pick sequence follows the slope of the marker with both
  jaw orientations, then tries straight down, then −5° and +5° around the
  marker's axis.
- **Grip point:** 12 mm from the marker's origin towards the cap, then 16.7 mm
  towards the tail.
- **Contact:** in the last 25 mm of the descent, the pads may overlap anything
  in the Scene by up to 5 mm, including the map and the bin. The fingers may
  not. During the lift, the overlap of the pads and of the marker must shrink
  until both are clear. For the map, the depth is measured per cube, so a deep
  overlap can read as less than 5 mm.

These limits describe the planned geometry, not the grip force. A pad that
reaches the bin presses on it. The adapter, jaw motion and effort settings have
not been tested on hardware.

## Use your own part

Train a detector for the part with the
[marker recipe](https://github.com/pastoriomarco/sdg_training_custom/tree/main/rf-detr-seg/markers)
as a starting point. Use the same object frame, in metres, for training, the
simulated part and the pose mesh. Then change the class order, meshes,
symmetries, grasps, jaw opening and approach together, and check the poses on
one part before adding a pile.
