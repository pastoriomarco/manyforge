# UFACTORY UF850 (arm)

The arm: every link from the root to the flange. Its `flange` frame role
(`link_eef`) is the attachment interface a tool mounts on.

Derived from the combined bundle `../uf850_xarm_gripper` by
`scripts/models/cut_combined_model.py` (robot/tool split), cut at
the fixed joint `gripper_fix`. The tool half is `../xarm_gripper`.

```bash
python3 scripts/models/cut_combined_model.py \
  --urdf manyforge_example_models/models/uf850_xarm_gripper/uf850_xarm_gripper.urdf \
  --srdf manyforge_example_models/models/uf850_xarm_gripper/uf850_xarm_gripper.srdf \
  --mount-joint gripper_fix \
  --arm-name uf850 --arm-out manyforge_example_models/models/uf850/uf850 \
  --tool-name xarm_gripper --tool-out manyforge_example_models/models/xarm_gripper/xarm_gripper
```

Contents:
- `uf850.urdf`, `uf850.srdf`
- `component.yaml`: the component descriptor. Kind `robot` (`ufactory.uf850`), lanes `mock` and `real`. It is placed only as the arm member of its robot controller `ufactory.uf850_controller` (`components/robot_controller/`), on every lane; the real lane runs the xArm vendor adapter (`manyforge_xarm_control/vendor/README.md`).

Element text, geometry, origins, limits and vendor tags are copied unchanged;
only `<robot name>` and the mount joint's parent link differ. The cut drops the
combined SRDF's collision pairs that cross the mount. Apply disables collisions
between the two rigid link groups that meet at a mount; any other arm-tool
pairs that never touch are listed on the Deployment's attachment row
(`collision_exclusions`; Components page: **Collision exclusions with parent**).

Meshes are not copied: the mesh URIs keep pointing into `../uf850_xarm_gripper/meshes/`,
and the model family's `accepted_package_uri_prefix` and `resource_root` name
that folder. Upstream sources, revisions and licenses are recorded in
`../uf850_xarm_gripper/README.md` and `../uf850_xarm_gripper/licenses/`
(`xarm_ros2.LICENSE`).

## Joint acceleration limits

Every arm joint (`joint1` to `joint6`) has `acceleration="10.0"` rad/s² in its
`<limit>`. This is the vendor planning value: `max_acceleration: 10.0` on all
joints in `xarm_moveit_config/config/uf850/joint_limits.yaml` of xarm_ros2. It
is about half the controller maximum: UFACTORY's hardware specification allows
up to 1145 °/s² (about 20 rad/s²) per joint (UFACTORY 850 technical
specifications, https://docs.850.ufactory.cc/8.technical_specifications.html).
The `joint_limits.yaml` of `xarm_description` carries only effort, so the
expanded upstream URDF had no acceleration limits; ManyForge adds them. The gripper joints declare none.
