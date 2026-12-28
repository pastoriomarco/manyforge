# Marker pose meshes

The uncapped body (`marker_uncapped.obj`, 151 mm long) shares the
capped marker's origin and axis. The loose cap (`cap.obj`, 54.5 mm
long) has a centred origin and extends along X. Each mesh stands for all
colours of its shape. A loose cap needs its own grasp definition.

The three geometry-only files match the vertices and triangle indices
of the measured marker set v1 produced for
[synthetic data generation](https://github.com/pastoriomarco/sdg_training_custom/tree/dev/custom_sdg/marker_assets).
The representative source files are `yellow_capped.obj`,
`yellow_uncapped.obj` and `cap.obj`. Material references, texture coordinates
and image files are omitted. Units and winding are unchanged.

The capped marker is 157 mm long and approximately 15 mm across the cap.
Its origin is 75.5 mm from the back end. Positive X points towards the tip,
so the mesh spans −75.5 to +81.5 mm along X. The perception model treats X
as a continuous symmetry axis.

## Optional collision meshes

Each `*_collision.obj` uses the corresponding v1 mesh above as its source
and keeps its units and frame. These files are separate from the pose meshes.
The example Scenarios still use the v1 meshes.
The largest sampled distances below include checks in both directions.

| Collision mesh | Triangles | Largest sampled distance |
| --- | ---: | ---: |
| `marker_capped_collision.obj` | 9,804 | 0.02412 mm |
| `marker_uncapped_collision.obj` | 3,960 | 0.02412 mm |
| `cap_collision.obj` | 3,576 | 0.03846 mm |

We removed redundant profile rings and simplified the axial curves.
For the markers we used a 0.012 mm chord tolerance and kept every fourth
angular sample away from gripping surfaces, ribs and vent boundaries.
Both keep the original barrel triangles. For the loose cap we used
0.025 mm on the rounded end, every fifth angular sample there, every
fourth inside the bore and eight of every ten around the ribs. We kept
the full outer cylindrical grip surface and all three vents.

The distance check sampled vertices, edge midpoints, triangle centres
and 30,000 area-weighted random points per surface. These measurements
do not bound the error at every possible contact.
