# Motion defaults

A Program sets its speed and path settings once, as **motion defaults**, and
its motion nodes inherit them. This page covers how nodes inherit them, how to
override them per node, change speeds during a run, and request a blend
between successive moves.

## 1. The four motion-default fields

These node fields can inherit a Program value:

| Field | Meaning | Ceiling |
| --- | --- | --- |
| `velocity_scale` | Velocity scaling, above 0 up to 1 | Yes |
| `acceleration_scale` | Acceleration scaling, above 0 up to 1 | Yes |
| `translation_tol_m` | Cartesian translation tolerance, in metres | No |
| `blend_radius_m` | Corner blend radius, in metres (Follow Cartesian path only) | No |

The motion nodes that carry them are Move to joint target, Move to pose,
Follow Cartesian path, Move until signal and Probe search.

Fields with the same name inside a node's other settings are separate values.
They never inherit: for example a waypoint's own `blend_radius_m`, or the pick
motion options' `acceleration_scale` and `translation_tol_m`.

## 2. Inheriting the Program value

A motion default is a Program parameter **named exactly like the field**, for
example a `float64` parameter `velocity_scale`. When a node field inherits, it
reads that parameter (`value_sources: {velocity_scale: {kind:
program_parameter, reference: velocity_scale}}`).

- A Program parameter with another name, for example `cycle_velocity`, is not
  a motion default. A node can still read it as a dynamic source (section 4).
- When the Program has no parameter of that name, the node uses its own value,
  or the catalog default when it sets none.
- When the Program has the parameter, each node field must either inherit it
  or set its own value. Program validation reports a field that does neither.

**Program settings → Motion defaults** edits the declared motion defaults
together. Each field shows its parameter and how many nodes inherit it. A field
whose parameter the Program does not declare is shown as such and has no
input; the other fields stay editable. **Update motion defaults** changes the
declared values in one edit, with Undo and Redo.

## 3. Overriding a value on one node

Set a literal on the node to override the Program value. In the node
properties, clearing the literal returns the field to **Use Program default**
when the Program declares the parameter.

`velocity_scale` and `acceleration_scale` are ceilings: a literal may not be
above the Program value. When **Update motion defaults** lowers a ceiling
below some node literals, Composer lists them and asks whether to reduce them
to the new value or cancel.

## 4. Speeds that change while the Program runs

A motion-default field can read any value source, like other node fields: a
blackboard key, a key field, an expression, or another Program parameter. Use
this for a speed that a node or the operator sets during the run.

- The source must give a number. Program validation checks the type.
- When the move starts, its value is checked. If it is out of the field's
  range (for a scale: above 0 up to 1), the node fails with
  `node_input_unavailable`. If a `velocity_scale` or `acceleration_scale`
  value is above the Program parameter of the same name, the node fails with
  `motion_value_above_program_limit`. In both cases the move is refused before
  any motion; the value is never reduced silently.
- **Motion defaults** shows how many nodes read such a source as "dynamic".
  Updating the Program value does not change them.

## 5. Adding, replacing and copying nodes

Adding a node keeps every value and source it comes with, at every depth.
Only its unset motion-default fields inherit, on the node and on all its
children. The same applies when you replace a subtree, change a node's kind,
or insert a Pick or Place subtree. New nodes from the palette, and a node
whose kind you change, start with the four fields unset, so they inherit.

**Copy**, **Paste** and **Duplicate** make an exact copy except for names:

- Each copied node gets a new name (`pick_approach` becomes
  `pick_approach_2`).
- A reference from one copied node to another is renamed with it: a node
  outcome key `node_outcome.<node>`, in a key setting, a value source or an
  expression (`key.node_outcome.<node>`).
- References to nodes outside the copy, and all blackboard keys, stay as they
  were.

## 6. Blending between moves

Set `blend_zone_m` on Move to joint target, Move to pose, Follow Cartesian
path, or Move until signal to request a continuous join when the immediately following move in
the same branch is eligible and uses the same robot. Set **Look-ahead
motions** in Program settings under **Execution timing** to a positive
value (`look_ahead_motions`). A zone is a TCP distance in metres from the
first move's target, at most half of either move. Inside the zone the robot
rounds the corner instead of stopping at the target; outside it a linear
move keeps to its straight line. The corner is a smooth curve that uses at
most half of each move and never makes the robot move backwards. Two
moves in a straight line stay a straight line. The speed changes smoothly
from the first move's speed to the next move's and never exceeds the faster
of the two; it drops below both only where the curve or the acceleration
limits require it. Joint acceleration limits and tool speed caps always
hold, and a jerk limit applies only if the robot defines one. A reversal
turns around inside the zone instead of reaching the exact point; use zone 0
to reach it. If a corner cannot be made, the first move stops at its target
and Runtime and History show the reason. Over the corner the speed and
acceleration limits, the TCP speed limit included, pass from the first
move's to the next move's along the same smooth curve as the position: the
first move's at the start of the corner, the next move's at its end, a mix
in between. So after a slow move the robot already speeds up inside the
corner, and may exceed the slow move's limits there; to keep a motion slow
up to its target, make the zone smaller or use zone 0. Collision and contact
rules switch at the hand-over: the first move's rules hold until the
controller accepts the joined path, and the next move's rules hold for the
whole joined path from then on. A contact window such as "from 0.8 of the
move" is measured over the next move's own part, from the hand-over to its
end. If the corner needs a contact the next move does not allow, the join is
refused before it is sent and the first move ends exactly. A Move until
signal blends both ways, and its signal rule switches at the hand-over like
the collision rules: see
[When a move takes over a moving robot](INTERRUPTS.md#3-node-rules-move-until-signal-and-probe-search).
Its zone takes effect only when an end without a trip continues to the next
move (`on_no_signal: success`, the default) and it has no `stop_pose_key`.
A Probe search never blends, in or out. Another robot's move between the two keeps the branch's
order, so the first move ends exactly. The property editor notes when a zone can never take effect,
and Runtime and History name the reason when a zone is not used during a
run. Leave the zone unset or zero for an exact stop. `blend_radius_m` controls corners
inside a single Follow Cartesian path. A blend zone is local to the node and
can come from a value source, such as a blackboard key.

A join requires a controller lane that supports scheduled replacement and
a feasible, validated path. A first move that publishes its outcome finishes
exactly so that outcome can be acknowledged before the successor runs.
Preparation alone does not start the next move.

A Scene change while the next move is prepared does not cancel the blend:
the runtime collision check follows the latest Scene through the joined
path. The next move's goal is the one taken when it was prepared. To have it
checked again, set `blend_recheck_goal` (**Re-check next goal before
blending**) on the first move: just before the blend is sent, every frame the
next move's goal uses (target, offset, goal frame) is resolved again against
the latest Scene and robot states. If any moved, the blend is not made, the
first move stops exactly at its target and the next move is planned again
from there; Runtime and History show "The next motion's goal moved before it
was sent". The setting applies only with a blend zone above 0.
When the controller accepts the scheduled replacement, the first move
completes successfully and the successor takes ownership of the joined path.
If the join is unavailable, misses its send window, or is refused by the
controller, the first move follows its exact path to the endpoint and the
next move starts normally from standstill. Check Runtime and History for the
reported outcome. A missing controller answer is not a rejection.

A step between the two moves whose **Timing** is **In flow**, such as **Set
output**, does not prevent the blend. It is sent when the controller accepts
the joined path, shortly before the robot enters the corner. Several such
steps are sent in Program order. Without a blend nothing is sent early:
the first move stops at its target, the steps run, then the next move starts.
If a step sent this way fails, the next move is already running. It is
stopped, and Runtime and History name the failed step as the cause.

A competing motion can be admitted while the controller is answering a
scheduled replacement. Its priority is compared once that answer settles.
The successor's priority applies if the replacement was accepted, and the
first move's priority applies if the controller refused it. Admission of
the competing motion alone does not establish which move wins. The motion
node's `preempted_result` controls whether preemption or a priority refusal
is treated as success or failure.

A motion refused for its lower priority changes nothing: the running move
continues and still blends into its next move. An accepted one takes over the
running move, and that move's blend is withdrawn.

A take-over joins the new motion while the robot is still moving. When no
join within the limits exists, for example into a motion that reverses the
robot's direction at speed, the running move is stopped with its configured
Stop. If that Stop completes as `spring_back_hold`, the new motion then starts
from rest. After any other mode, a fallback mode included, the new motion
fails. To let a motion of higher priority take over in every direction, use
`spring_back_hold` with a deceleration time the robot can keep at that speed.

Apply checks the configured lane and Stop settings even before the
controller connects. It cannot confirm live controller readiness.
See [Stop settings for blending](../operations/STOP_PROFILES.md#stop-settings-for-blending).

### Setting outputs along a move

**Motion triggers** (`triggers`) on a move set outputs while the robot moves,
without a separate step. Each one names an output, its value and a point: a
distance along the TCP path or a time, from the start or the end of the move.
An output that declares a lag is sent that much earlier. Each trigger fires
once. The move does not wait for the output's answer.

- **Blended into**: a start point that the blend cuts off fires when the
  controller accepts the joined path. Set `point_if_not_blended_in` for a
  different point when the move starts from standstill.
- **Blending out**: an end point is no longer reached, so the trigger fires when
  the controller accepts the joined path. Set `point_if_blending_out` to choose
  a point before the corner. While the controller has not answered yet, a
  trigger due there waits for the answer.
- **Order at the corner**: first what the first move had left, then the **In
  flow** steps between the moves, then what the blend cut off the next move.
- **Not on the path**: a point beyond the move's length fires at its start.
- **Stop**: triggers that fired stay done, the others don't fire. When the same
  move is resumed, only the others fire, and distances from the start include
  the part already travelled.
- **Failed write**: the move that is running is stopped, and the move with the
  trigger fails with `motion_trigger_write_failed`.

History lists every trigger of a move, whether it fired, when and at which
point.

## 7. Automatic motion retries

The default retry count is three. Set `automatic_retries` from 0 to 10
and `automatic_retry_delay_s` from 0 to 60 seconds (default 1). Zero
retries disables automatic retries. Eligible planning failures with no
motion and eligible collision Stops share the same count. See
[Automatic retry after a collision Stop](../operations/STOP_PROFILES.md#automatic-retry-after-a-collision-stop)
for the relative-move restrictions and the conditions for another attempt.
