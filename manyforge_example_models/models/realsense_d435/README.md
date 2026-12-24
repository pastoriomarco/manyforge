# Intel RealSense D435

The camera model `intel.realsense_d435` (kind `camera`, spec 100 §6.9)
is a plain D435, the eye-in-hand camera of the real-lane validation on
UFACTORY's Lite 6 / xArm camera bracket
([`ufactory.d435_bracket`](../d435_bracket/README.md)). Adapter family
`realsense` on every lane (as the D405, `../realsense_d405/README.md`).

## Frames

The root `camera_link` is the mount. The depth and colour optical frames are
under it as in `xarm_description` `urdf/camera/realsense_d435i.urdf.xacro`
(colour 15 mm from depth). No IMU frames (a plain D435); no infrared frames
(not streamed). Link names are the driver's defaults (camera_name `camera`).
On the bracket, the bracket's mesh draws the camera body (no visual here).

## Collision

The body as a box of the datasheet's 90 x 25 x 25 mm (Intel RealSense D400
series datasheet, D435 module) in `camera_link`, centred at
`(-0.0082, -0.0175, 0)` m, where the bracket's mesh places the body.
A curated model carries its own collision. At the designed seat it sits on
the bracket's plate box without overlapping it; across the attachment the
two are Adjacent anyway (the composition disables those pairs).

## Mass

72 g (Intel RealSense D400 series datasheet), at the centre of the camera body
in `camera_link`, `(-0.0082, -0.0175, 0)` m: the centre of the body's bounding
box (25 x 90 x 25 mm) in UFACTORY's `d435_with_cam_stand.stl`, expressed in
`camera_link` through the bracket's seat offset (uniform density). With the
gripper hanging through the bracket, it is part of the tool payload sent to
the controller.

## On the bracket

```json
"components": [
  {"component_id": "lite6", "component_profile_id": "ufactory.lite6_controller", "lane": "real", "configuration": {...}},
  {"component_id": "lite6_robot", "component_profile_id": "ufactory.lite6", "owner": "lite6", "role": "arm", ...},
  {"component_id": "wrist_bracket", "component_profile_id": "ufactory.d435_bracket",
   "frame_prefix": "", "model_source": {...d435_bracket.urdf/.srdf...}, "target_settings": {},
   "configuration": {"runtime_kind": "ros2_control", "runtime_configuration": {"component_streams": []}}},
  {"component_id": "wrist_camera", "component_profile_id": "intel.realsense_d435", "lane": "real",
   "frame_prefix": "", "model_source": {...realsense_d435.urdf/.srdf...}, "target_settings": {},
   "configuration": {"runtime_kind": "ros2_control",
                     "runtime_configuration": {"camera": {"serial": "<the D435's label serial>"}}}},
  {"component_id": "lite_gripper", "component_profile_id": "ufactory.lite_gripper", ...}
],
"attachments": [
  {"parent": {"component_id": "lite6_robot", "interface": "flange"},
   "child": {"component_id": "wrist_bracket", "interface": "mount"}},
  {"parent": {"component_id": "wrist_bracket", "interface": "camera_seat"},
   "child": {"component_id": "wrist_camera", "interface": "mount"}},
  {"parent": {"component_id": "wrist_bracket", "interface": "flange"},
   "child": {"component_id": "lite_gripper", "interface": "mount"}}
]
```

The `serial` is optional: without it the only RealSense camera on the host is
used (see the [Real robot setup](../../../docs/operations/REAL_ROBOT_SETUP.md#connect-a-realsense-camera)).

The camera's attachment has no `pose` (identity: the bracket's designed
place) until the hand-eye calibration writes the measured one with its
`calibration` record (spec 430 §3.2): the pose of `camera_link` in the
bracket's `camera_seat`. Changing it moves the camera only; the gripper on
the bracket's flange and its TCP stay where they are.

Contents:
- `realsense_d435.urdf`, `realsense_d435.srdf`: the model (no groups).
- `licenses/xarm_ros2.LICENSE`: the licence of the frames' source (repository
  root `LICENSE` of xarm_ros2; listed in the repository `NOTICE`).
- `vendor/d435.params.yaml`: the driver's parameters (1280x720 at 30 fps depth
  and colour, aligned depth, TF off, global time); the driver image is the
  D405's (`../realsense_d405/vendor/Dockerfile`, which copies both files).
