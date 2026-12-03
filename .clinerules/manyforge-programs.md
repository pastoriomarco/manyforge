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
- Grasp poses: a relative goal on a `scene_resource` is measured from the part's centre.
  Take the grasp offset from the reference example for the same gripper and scale it to
  your part's size (where the TCP sits differs by gripper: between the fingers on the Lite
  gripper, at the flange on others). Never put the TCP below the part's bottom face.
- Gripper width: check the object fits the gripper's stroke (Robotiq 2F-85: 85 mm).

## Before you answer

- List the changes you claim versus the example, and check each one is really in the YAML.
  Remove any claim that isn't.
- Keep the answer short: what the Program does, how it differs, the validator result.
- Do not write into this repository unless the user asks for it.
