# Intel RealSense D405 camera

The camera model `intel.realsense_d405` (kind `camera`, spec 100 §6.9): the
D405's body and frames, mounted on a robot flange next to the tool (eye in
hand) or standing in the cell at its root pose. Its adapter family is
`realsense` on every lane:

| Lane    | What runs                                                                                     |
| ------- | --------------------------------------------------------------------------------------------- |
| `real`  | the RealSense driver in its own container (`vendor/Dockerfile`), started by the container starter |
| `isaac` | nothing: the simulator's camera topics, named in the Deployment, are watched                   |
| `mock`  | nothing (passive)                                                                             |

Contents:
- `realsense_d405.urdf`: frames and body from realsense-ros 4.59.2
  `realsense2_description/urdf/_d405.urdf.xacro` (Apache-2.0, nominal
  extrinsics), no mesh; root `camera_bottom_screw_frame` (the mount), images in
  `camera_color_optical_frame`.
- `realsense_d405.srdf`: no groups.
- `vendor/Dockerfile`: the driver image (`manyforge-realsense:2.59.2`).
- `vendor/d405.params.yaml`: the driver's parameters (1280x720 at 30 fps,
  aligned depth, global time, TF off).

## Mount pose

No nominal mount pose is shipped yet: the D405 bracket is the
maintainer's own and its designed offset is still to be measured, so an
attachment row without `pose` places the mount frame at the parent's
interface frame (identity). The hand-eye calibration result replaces it
(the attachment's `pose`, with its `calibration` record, through Draft +
Apply); changing it restarts the machine (the rule for tools).
