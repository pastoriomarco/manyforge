# UFACTORY camera bracket (RealSense D435)

The bracket model `ufactory.d435_bracket` (a passive tool, kind `tool`
without a `gripper` section; spec 100 §6.9):
UFACTORY's Lite 6 / xArm camera bracket as `xarm_description` models it
(`urdf/camera/realsense_d435i.urdf.xacro`, used by `xarm_device_macro.xacro`
with `add_realsense_d435i`). Nothing to drive, no lane (`lanes: {}`). Its
`roles.frames` (`flange`, `camera_seat`) are its attachment interfaces; its
TCP `tcp` is the pass-through flange.

## The chain arm → bracket → gripper, camera on the seat

In `xarm_description` the bracket sits on the arm's end link (`link_eef`) and
the gripper attaches to that same link. Here:

- the root `d435_bracket_mount` carries the mesh and mounts on the robot's
  `flange` interface (the Lite 6's `link_eef`), identity pose;
- `d435_bracket_flange` (identity from the root) is the pass-through `flange`
  interface: the gripper mounts there, so the arm's tool and End-effector TCP
  are the gripper's (a tool on a passive tool's `flange` is the tool of what
  carries it); with nothing there, the bracket's own `tcp` on this link is;
- `d435_bracket_camera_seat` is the D435's `camera_link` at the bracket's
  designed offset (`xyz 0.06746 -0.0175 0.0237`, `rpy π -π/2 0`): the
  `camera_seat` interface the camera ([`intel.realsense_d435`](../realsense_d435/README.md))
  mounts on. Its attachment pose (identity by default) is what the hand-eye
  calibration measures and writes; the gripper is untouched by it.

The bracket runs no process: the arm's launch publishes its links and the
mounts on it (camera and gripper). Its Deployment row and attachments: see
the D435's README.

## Collision

The plate only, as one box around it in UFACTORY's mesh: 92.7 x 75.8 x 3 mm,
centred at `(0.00845, 0, 0.0015)` m in `d435_bracket_mount` (x -37.9 to
54.8 mm, y +-37.9 mm, z 0 to 3 mm: the disc of radius 37.9 mm on the
flange and its arm towards the camera, whose body starts at x 55.0 mm). The
camera body's collision is the camera model's own box
([`intel.realsense_d435`](../realsense_d435/README.md)), so the two do not
overlap.

## Mass

About 9 g (maintainer: 8 to 10 g), at the centroid of the plate's closed
shell in the visual mesh, `(0.0220, 0.0001, 0.0015)` m in `d435_bracket_mount`
(uniform density). Both are approximate: the 3D-printed bracket has a
reinforced plate compared with UFACTORY's STL, so its mass and centre differ
somewhat from the mesh's. With the gripper on its flange it is part of the tool payload sent
to the controller.

Contents:
- `d435_bracket.urdf`, `d435_bracket.srdf`: the model (no groups).
- `meshes/visual`: `d435_with_cam_stand.stl` from
  `xarm_description/meshes/camera/realsense` (BSD-3-Clause, Copyright (c) 2018,
  UFACTORY Inc.): the plate and the camera body in one file. The URDF uses
  it as the visual only (the collision is the plate box above).
- `licenses/xarm_ros2.LICENSE`: the licence of those meshes (repository root
  `LICENSE` of xarm_ros2; listed in the repository `NOTICE`).
