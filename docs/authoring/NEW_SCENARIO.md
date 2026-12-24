# Build a Scenario from scratch

A Scenario is a Program (the behavior tree), a Deployment (the components of
the cell and their settings) and a Scene. This page builds one in the
workbench, starting from an empty cell, and saves it as a project. Loading an
example from `examples/` and changing it is the other way to start.

## Steps

1. **Start from Untitled.** When ManyForge starts without a Scenario, the
   built-in Untitled Scenario is already open as your Draft: no components, an
   empty Program, an empty Scene. Go on with step 2. If another Scenario is
   open or applied, press **New** (top bar): it empties the cell and replaces
   what is open with Untitled. Save is disabled for Untitled; you save it in
   step 5.
2. **Add the components** (Components, **Add component**). Pick the kind and
   the entry, check the component id, then **Add to Draft**. Every arm is
   under **Robots**, by vendor. An arm with its own robot controller (a Lite
   6, UF850 or UR, for example "UFACTORY Lite 6") adds the arm with its robot
   controller and I/O; the robot controller is the owner, the arm and I/O
   banks are its members. For each component, choose its **Lane** under
   **Placement and lane** (a member runs on its owner's lane). Components of
   one Scenario may use different lanes, for example a Mock robot next to a
   Real I/O bank.
   - A robot comes with its controlled Stop settings filled in from its model
     (**Stop settings** on its page; see
     [Controlled Stop profiles](../operations/STOP_PROFILES.md)). Check them
     before you apply.
   - An I/O bank on the Real lane needs its PLC side running
     ([I/O banks](IO_BANKS.md)).
   You can **Apply** and save now, before writing a Program: an empty
   Program (no nodes and no Scene content) is accepted, the components come
   up, and Execute stays unavailable until a Program is applied. Such a
   Deployment Apply empties the Scene, as New does.
3. **Write the Program** (Program). Drag a node from the **Nodes** palette onto
   the canvas. A Program has exactly one root: to run several steps, start
   with a **Sequence** node and add the steps under it. While the Program is
   unfinished (nodes or Scene content that do not yet form a valid Program),
   Apply stays disabled; hovering over it shows the reason.
   - What the Program needs is checked against the cell at Apply: every
     component, target and model it refers to must be in the Deployment, and
     a Program with assistant nodes needs a Deployment with an assistant
     (otherwise Apply refuses it with `program_assistant_unavailable`).
4. **Apply** (top bar). Apply shows the Preview (components added, Program
   impact) and asks once to confirm. The components come up **Prepared**. If
   Apply is refused, see
   [When an Apply or Load fails](../operations/DEVELOPMENT_WORKBENCH.md#when-an-apply-or-load-fails).
5. **Save Scenario as** (top bar). Pick a project folder (on the development
   workbench, under `examples/`) and a name. The Scenario now opens from that
   folder, and Save writes there. Save writes what is applied: Apply later
   edits before you save them.
6. **Run it.** **Execute** (Program panel) offers **Activate and execute**
   while components are not enabled: it prepares and enables them, then runs
   the Program once. Motion starts held; press **Run** in the Motion panel.

## Checking objects during a run

Use **Check object** (`scene.check_object`) before a step that needs an
object to be present, carried, or absent. Choose a Scene resource directly
or bind `scene_resource_id` to a `scene_resource` blackboard key. Choose
one or more states in `succeed_when`.

| State | Meaning |
| --- | --- |
| `absent` | The object is absent from the live Scene. |
| `free` | The object is in the live Scene and has no carrier. |
| `carried` | The object is attached. If you also set `target`, it must be attached to that component and command target. |

You can set `target` only when `succeed_when` includes `carried`.
Each execution reads the Scene once and sees Scene edits completed by
earlier steps of the same run. A mismatch fails with
`scene_object_not_matched`. The details identify the object, the state found
and, if carried, the component and command target carrying it. A failed
Scene read fails the check. It cannot satisfy `absent`.

For example, put a check with `succeed_when: [carried]` and the expected
gripper target before **Detach carried object** in a **Sequence**. The detach
runs only if the check passes. To handle a mismatch in the Program, put that
Sequence first in a **Fallback** and put the alternate steps second. The
check describes the state at the time of its read.

### Missing objects and poses

| Step | Failure to look for |
| --- | --- |
| **Get object pose**, in the cell frame | `object_not_found` when the object has been removed. |
| **Get object pose**, expressed in another frame | `missing_reference` with reason `program_scene_resource_missing` when the object or named Scene frame is missing. Check whether the object was removed or the Scene was reloaded. |
| **Plan pick sequence** | `scene_object_state_conflict` with reason `pick_selected_object_not_detached` when the selected object is missing or is no longer free. |
| **Plan place sequence** | `scene_object_state_conflict` with reason `place_selected_attachment_unresolved` when the selected attachment cannot be resolved. |
| **Detach carried object** | `owner_request_failed` with reason `carried_attachment_invalid` when the required attachment is missing or belongs to a different target. |

Pick and place planning include the selected `scene_resource_id` in the
failure details. For relative motion references and collision checks, see
[When a move uses the Scene](COLLISION_RULES.md#when-a-move-uses-the-scene).

**Build scene selection** handles unavailable candidates, object poses and
Scene reads with `unavailable_policy`. It defaults to `pause_for_operator`.
Set it to `condition_failure` to let the tree take its failure branch. The
underlying codes are `selection_candidates_unavailable`,
`selection_object_pose_unavailable` and `selection_scene_unavailable`.

The model service keeps the candidate list (poses, shapes and sizes) for the
run; the scene-selection context written to `output_key` holds the request
text, the candidate ids and `scene_context_id`, the id of the kept list. In
**Query model**, fill a prompt variable of type `scene_context` from the
context's `scene_context_id` field; the prompt receives the kept list. Query
model and **Validate scene selection** fail with
`selection_context_unavailable` when the model service no longer holds the
list: after it restarted during the run, or when the same Build scene
selection step built again, which replaces its list (a copied key still
holding the older `scene_context_id` then fails). Run Build scene selection
again.

Each build is recorded in History as a `program_scene_selection_build`
record, whatever the assistant's audit settings: the request text, the
candidate ids and their count, the Scene revision the list was read at and a
digest of the full list. The full list itself is in History only when Query
model stores its arguments or prompts. The candidate ids together and the
request text are Program value texts: a build whose ids together, or whose
request, exceed 16 KiB fails with `program_value_capacity_exceeded`; narrow
it with `candidate_object_ids`.

## Setting a simulator entity's pose

**Set simulator entity pose** uses the Scene resources declared for the run
and their simulator mappings. Choose a mapped entity and express its pose
in the cell frame, a mapped target frame or another mapped entity's frame.
Removing an object from the live Scene during the run does not clear its
simulator mapping. If the entity still exists in the simulator, the node
can move it and waits for the simulator's result. The run is refused if the
Deployment has no simulator. Use **Check object** first if the Program also
requires the object to be present in the live Scene.

## Next

- Doing these steps over the API instead of the GUI:
  [`scripts/smoke-new-scenario-api.py`](../../scripts/smoke-new-scenario-api.py)
  does steps 1 to 5 with a Mock Lite 6 and a Mock I/O bank, then loads the
  saved Scenario back and checks that the components are Prepared. Each step is one
  function that names the route it calls. Run it from the repository folder
  while the workbench runs (it empties the cell first):
  `python3 scripts/smoke-new-scenario-api.py --confirm-replace-cell`
- Signals and interrupt rules: [Interrupts](INTERRUPTS.md)
- Speeds and tolerances: [Motion defaults](MOTION_DEFAULTS.md)
- Load, New, Apply and Revert in detail:
  [Development workbench](../operations/DEVELOPMENT_WORKBENCH.md#load-new-activate-execute-run)
