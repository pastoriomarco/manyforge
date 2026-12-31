# Pollen Robotics PincOpen

PincOpen works in Mock and Isaac. ManyForge has no driver for the real gripper.
The UFACTORY Lite 6 adapter is provisional.
Mount po_mount at identity on the flange. The default po_tcp
is a closed-jaw reference on the midplane, 118.492 mm ahead of the flange.
The 10 mm adapter envelope and servo box are provisional. They have no
validated fasteners, wiring clearance, mass properties or load rating.

Derived from [Pollen Robotics PincOpen](https://github.com/pollen-robotics/PincOpen/tree/1b5a3dc83cb4eae042d535bda3765b9e12a9b8a7)
under CC BY-SA 4.0, see licenses/PincOpen.txt. The model mirrors and groups
the published STLs and converts mm to m. The jaws use recessed collision
meshes. The other links use convex collision meshes. Omitted internal cam and driving rods are approximated by a
fixed transmission envelope. Six moving links describe the two output
parallelograms. Pins, bearings and fasteners are omitted.

The commanded coordinate q is the right inner arm opening angle in radians
relative to the closed CAD pose. It is not a calibrated servo angle. Five
mimic joints keep the opposite arm, outer rockers and jaws synchronized.
Each jaw has a 40 mm link with 11.5 mm between the inner and outer pins.
The moving reference plane advances relative to po_tcp by
40 × (cos(π/6 − q) − cos(π/6)) mm. The ideal gap is
80 × (sin(π/6) − sin(π/6 − q)) mm. The simulated range 0 to 1.1 rad
gives about 83.6 mm travel, with a peak reach shift of 5.36 mm.
The limits, effort, speed and stop tolerance are simulation choices.
Self-collision exclusions cover linkage interfaces and finger contact.

The fixed housing collision mesh is expressed relative to po_tcp with the
inverse TCP offset to give the carried marker an unambiguous rigid parent.
The fixed housing keeps its physical position.

## Mesh fidelity

Each stock jaw has two closed collision meshes. The support has 372
triangles and the pad has 242 on both sides. Their
interface is at local Y = −4.75 mm on the left and +4.75 mm on the right.
The visible pad uses the original Tip_Support surface. Both jaws use the
same stock pad files (po_left_pad_*). The right visual and collision
geometries rotate 180° around jaw X. Jaw and pad frames stay unchanged.
Compared with the former right meshes, bidirectional vertex and face
centroid samples differ by at most 0.036 mm visually and 0.061 mm for
collision. Both the transverse grip recess and the longitudinal
groove remain open. Converting the whole jaw to a convex hull fills them.

At local X = 25.27 mm and Z = 0, the left jaw's inner collision face is
at Y = −9.598 mm and the visual face at −9.583 mm. At X = 35 mm on the
same line the faces are at −10.755 and −10.707 mm. The right jaw has
the opposite Y signs. These are sample sections. Isaac Sim uses separate
convex segments that approximate the transverse recess and bridge the
longitudinal groove. Compare the simulated contacts separately.

The 16 stock STLs occupy 1,887,944 bytes.
The visual reduction and the collision meshes were checked separately.

For the original reduction before stock pad sharing, the comparison sampled every vertex and triangle
centroid plus 150,000 points by area (seed 42), measuring distance to the
nearest triangle on the other surface in both directions. The table gives
the larger result across directions. These are sample estimates.

| Part | Triangles per visual | 99th percentile (mm) | Maximum (mm) |
| --- | ---: | ---: | ---: |
| Body | 12,800 | 0.02624 | 0.08266 |
| Inner arm | 2,600 | 0.01084 | 0.03974 |
| Rocker | 900 | 0.00349 | 0.02450 |
| Finger and pad together | 8,300 | 0.01418 | 0.03516 |

The jaw recess and tip had sampled maxima of 0.03516 and 0.03114 mm.
This comparison checks the reduction against the original simulation
model. Physical jaw clearance still requires measurement.

## Jaw mesh coordinates

Each stock finger includes the linkage end. Preserve the pivot and mounting
features when replacing it. The origin of each moving jaw frame is the inner
pin centre. Local +X points towards the tip, +Y towards the left jaw and +Z
along the hinge axis. The contact face is on the negative Y side of the left
jaw and the positive Y side of the right jaw.

| Assembled jaw frame | X range (mm) | Y range (mm) | Z range (mm) |
| --- | ---: | ---: | ---: |
| `po_left_jaw` | −4.75 to 36.00 | −12.50 to 16.25 | −12.86 to 12.86 |
| `po_right_jaw` | −4.75 to 36.00 | −16.25 to 12.50 | −12.86 to 12.86 |

Supply both meshes in the jaw frame. Each optional pad has its own frame,
`po_left_pad` or `po_right_pad`, fixed relative to that jaw. The pad inherits
the jaw's SRDF exclusions, including the opposite jaw, and is excluded
against its own jaw and the opposite pad. Check physical fit and stroke
before use. The original joints and payload data are unchanged.

See [Jaw geometry](../../../docs/authoring/GRIPPERS.md#change-pincopen-fingers-or-add-pads)
for setup, TCP contact groups and the corresponding Isaac Sim changes.

## Optional long pads for bin picking

The card and Mock example use standard pads. In the Isaac bin example,
both jaw slots select the same pair of metre-scale assets in `meshes/`:
`pad_long_visual.stl` and `pad_long_collision.stl`. Leave the left mount
at identity and rotate the right pad 180° about local X. The extra pair
occupies 143,868 bytes, stored once for both sides.

This CC BY-SA 4.0 adaptation of the Pollen Robotics geometry above extends
the tip and transverse recess by 30 mm. It retains the mounting pattern,
with a 1.5 mm bottom chamfer and 0.5 mm around the remaining rear edges.
The collision proxy fills the mounting holes. The recess centre is about
55.25 mm along each jaw's local X. For the matching Scenario, use the
`long_pad_tcp` offset and pad-only contact settings described in the
[Isaac guide](../../../docs/operations/ISAAC_LITE6_PINCOPEN_BIN_PICKING.md).
These meshes are simulation assets. Mount strength and compliance have
not been tested.
