# Giotto marker workpiece

`giotto_marker_capped.obj` is the workpiece mesh of the bin-picking example
(`examples/mock_lite6_bin_pick_parts.scenario`, `examples/bin_pick_parts.program.yaml`):
a Giotto Turbo Maxi felt-tip marker with its cap on, 157 mm long and about
15 mm across.

It is a parametric model generated from measured dimensions, geometry only
(vertices and triangles, metres, no materials). Object frame: x along the
marker axis from the back end towards the tip, origin on the axis 75.5 mm
from the back end; the bounding box runs from x = -0.0755 to x = 0.0815 m.
The marker is close to round about x, so the perception component declares
x as a continuous symmetry axis.

It is not an official model of the product; Giotto is a trademark of its
owner.
