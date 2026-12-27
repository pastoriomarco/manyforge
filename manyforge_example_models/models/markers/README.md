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
