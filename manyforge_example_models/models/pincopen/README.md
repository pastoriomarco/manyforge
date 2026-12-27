# Pollen Robotics PincOpen

Mock and Isaac tool with a provisional UFACTORY Lite 6 adapter.
Mount po_mount at identity on the flange. The default po_tcp
is a closed-jaw reference on the midplane, 118.492 mm ahead of the flange.
The 10 mm adapter envelope and servo box are provisional. They have no
validated fasteners, wiring clearance, mass properties or load rating.

Derived from [Pollen Robotics PincOpen](https://github.com/pollen-robotics/PincOpen/tree/1b5a3dc83cb4eae042d535bda3765b9e12a9b8a7)
under CC BY-SA 4.0, see licenses/PincOpen.txt. The model mirrors and groups
the published STLs, converts mm to m and uses per-part convex hulls for
collision. Omitted internal cam and driving rods are approximated by a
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
The fixed housing keeps its physical position. The collision meshes are
outer convex approximations of the original hulls, with each source vertex
checked for containment after conversion to float32.

## Mesh fidelity

The seven visual meshes were reduced by quadric edge collapse with normal
and topology preservation. The complete STL set fell from 16,079,276 to
1,980,376 bytes. All seven collision files and the URDF and SRDF stayed
byte-identical. Across 111 equally spaced joint positions from 0 to 1.1 rad,
the 1,594 transformed collision vertices showed zero displacement.

For each visual surface, the comparison sampled every vertex and triangle
centroid plus 150,000 points by area (seed 42), measuring distance to the
nearest triangle on the other surface in both directions. The table gives
the larger result across directions. These are sample estimates.

| Part | Triangles per visual | 99th percentile (mm) | Maximum (mm) |
| --- | ---: | ---: | ---: |
| Body | 12,800 | 0.02624 | 0.08266 |
| Inner arm | 2,600 | 0.01084 | 0.03974 |
| Rocker | 900 | 0.00349 | 0.02450 |
| Jaw | 8,300 | 0.01418 | 0.03516 |

The jaw recess and tip had sampled maxima of 0.03516 and 0.03114 mm.
This comparison checks the reduction against the original simulation
model. Physical jaw clearance still requires measurement.
