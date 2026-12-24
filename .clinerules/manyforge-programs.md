# ManyForge Programs: how to write and check them

These rules apply whenever you write or change a ManyForge Program (a behavior tree,
`*.program.yaml`, api_version `manyforge.program.v5`).

## Always validate, then fix, until it passes

1. Write the Program to a file first, outside the repo unless asked: `/tmp/<name>.program.yaml`.
2. Run the validator: `scripts/validate-program/validate.sh /tmp/<name>.program.yaml --write-revision`
   - It loads the file exactly as ManyForge does (strict YAML, content identity, node catalog, both
     Program passes) and prints the first error with its path.
   - `--write-revision` computes `program_revision` for you. Never compute or hand-edit
     `program_revision`, and never build your own hashing or YAML tooling for it.
   - Expressions are checked by ManyForge's real expression engine. If the validator reports
     `expression_engine_unavailable`, don't build, install or download anything: say in your
     answer that the expressions were not validated.
3. Fix the reported error and rerun. Repeat until it prints `VALID`. Then fix every `WARNING`
   line too, except the "node catalog read from" one.
4. Only then present the Program. Show the validator's final `VALID` line with it.

## Before you write

- Start from the closest example in `examples/*.program.yaml` (a standalone
  Program, not a `.scenario/program.yaml`) and keep its structure.
- Check every `node_id`, parameter name and enum value against
  `manyforge_behavior/resources/node_catalog.yaml`. Don't guess a value.
  Example: gripper presets are `open` and `closed`, not `close`.
- How a value comes from a parameter, a blackboard key or a formula:
  `docs/authoring/EXPRESSIONS.md` (section 9, `value_sources`).
- Program `parameters` must be unique and sorted by `parameter_id`.

## While you write

- Every parameter you declare must be bound somewhere: a `value_sources` entry with
  `kind: program_parameter` and `reference: <id>`, or an expression using `param.<id>`.
  If you can't bind it, don't declare it.
- Exception: `velocity_scale`, `acceleration_scale`, `translation_tol_m` and `blend_radius_m`
  are motion defaults. Every motion node inherits the Program parameter of the same name
  without a binding, so declaring one is enough (bind it only to override per node).
- Every blackboard key you declare must be read or written by a node.
- When you base a Program on an example, keep each of its steps (approach, grasp, attach,
  retreat, transit, release, detach, retreat, return) unless you say why one is dropped.
- Grasp poses: a relative goal on a `scene_resource` is measured from the part's centre and
  places the gripper's `tcp` frame. Where that frame is (open fingers):
  - Lite gripper: `link_tcp`, at the fingertips (0.0836 m below the mount);
  - Robotiq 2F-140: `grasp_frame`, 0.20 m below the mount, ≈0.01 m above the finger-pad tips;
  - Robotiq 2F-85: the mount (flange) itself; the fingertips are ≈0.16 m below it.
- The fingertips must end between the part's mid-height and its bottom face, never below the
  bottom face or into the support. So the TCP's z above the part centre is between
  (fingertip distance below the TCP − half the part height) and (fingertip distance below the
  TCP). Reference: `examples/lite6_lite_gripper_pick_and_place.program.yaml` picks its 15 mm
  part at −0.0075 (fingertips at the bottom face).
- Up is −z in the tool frame: a relative move with `target_reference` = the gripper's `tcp`
  frame moves along the tool axes, whose +z points out of the gripper (down when it faces
  down). Lifts and retreats away from the part use NEGATIVE z (the examples use −0.05 to −0.1).
- Drop height: after attach, the part hangs below the TCP by the grasp offset. At the place
  pose the part's bottom must sit on the support's top surface (support centre z + half its
  height): not above it (the part falls), not below it (collision). TCP z = support top +
  (part centre-to-bottom) + grasp offset, all in the same frame. Prefer a relative goal on
  the support's scene resource over hard-coded base-frame coordinates.
- Gripper width: the part must fit the stroke across the closing axis. Lite gripper: each
  finger travels 8.1 mm (the example part is 15 mm wide); Robotiq 2F-85: 85 mm;
  2F-140: 140 mm.

## Before you answer

- List the changes you claim versus the example, and check each one is really in the YAML.
  Remove any claim that isn't.
- Keep the answer short: what the Program does, how it differs, the validator result.
- Do not write into this repository unless the user asks for it.
