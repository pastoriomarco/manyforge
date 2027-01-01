# Changelog

All notable changes to ManyForge are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).
Before 1.0, a minor release (0.x.0) may change public interfaces and file
formats; such changes are listed explicitly.

## 0.5.3 – 2027-01-01

### Changed

- The pick and place templates and the bin picking examples now descend and
  retreat with **Move to pose** and **Linear** motion instead of **Follow
  Cartesian path**. Existing Programs need no changes. See
  [Bin picking](docs/authoring/BIN_PICKING.md).

### Fixed

- A newly planned **Follow Cartesian path** now starts where the robot is. Before,
  if the first point of the path was within tolerance but not exactly at the
  robot's position, the path could start with a small step, and the move before
  it could not blend into the path. A path that starts outside the tolerance is
  still refused.

## 0.5.2 – 2027-01-01

### Fixed

- A step set to **In flow** between two blended moves, such as **Set output**,
  now runs at the corner without stopping the robot. Before, the run failed at the
  corner, Reset failed too, and ManyForge had to be restarted. If the step
  fails, the robot stops and the run shows which step caused it. See
  [Blending between moves](docs/authoring/MOTION_DEFAULTS.md#6-blending-between-moves).
- **Motion triggers** on a move now set their outputs at the chosen point of the
  move. Before, the move ran but the outputs stayed unchanged and no error was
  shown. If an output can't be written, the robot stops and the run shows the
  move that failed. An output answered after its move has ended gets its own
  History row, `motion_trigger_answered`. See
  [Setting outputs along a move](docs/authoring/MOTION_DEFAULTS.md#setting-outputs-along-a-move).
- A Stop that covers an I/O device now also prevents the output writes still
  waiting behind another write to that device. Before, they were sent after the
  Stop.

## 0.5.1 – 2026-12-31

### Added

- The PincOpen gripper works in Mock and Isaac. ManyForge has no driver for
  the real gripper. Choose fingers and pads and set the pad mounting poses in
  [Jaw geometry](docs/authoring/GRIPPERS.md#change-pincopen-fingers-or-add-pads).
  By default only the pads may touch the part. PincOpen checks for a stall
  over 0.5 seconds in Mock and Isaac.
- Two [Lite 6 bin picking examples](docs/operations/ISAAC_LITE6_PINCOPEN_BIN_PICKING.md)
  use PincOpen. `mock_lite6_pincopen_bin_picking` picks one marker.
  `sim_lite6_pincopen_bin_picking` uses long pads and a wrist camera to
  pick from a pile. If planning fails, it tries another marker from the
  same observation before starting the approach.
- A position gripper's Close step can set a [part held range](docs/authoring/GRIPPERS.md#part-held-range).
  In Isaac and Real the fingers must stall inside the range. Mock moves
  to the expected opening. Nodes and rules can read
  `workpiece_grasped.<command_target_id>` to check the grip.
- In History, use **Show pose** to see a failed move's rejected pose when
  the pose and model were recorded. **Previous** and **Next** step through
  the failed moves of the run, including those the Program handled.
- Failed pick and place plans show the contact rule, failed condition, sample
  index and progress along the move when recorded. Warnings and History
  distinguish an incomplete check from a confirmed collision.
- Relative moves can keep their reference vertical. In Move to pose, Follow
  Cartesian path and Move To, choose the part's length axis and match its
  slope or point straight down, with an optional fixed roll. See
  [Align a relative reference](docs/authoring/BIN_PICKING.md#align-a-relative-reference).
- Plan pick sequence can match a round part’s slope, optionally try straight
  down, then sample a limited roll range. Node catalog 5.3.0 adds the optional
  `synthesis.vertical_plane` setting. Existing Programs retain their search.
- The 3D viewer highlights current Program targets through other objects and map cells.
- During pick and place planning, the Workbench shows the robot and elapsed time.
- While Observe parts runs, the Workbench shows the perception component and elapsed time.

### Changed

- Grasp loss now comes from the gripper opening. Moving the object in the
  simulator alone no longer reports a loss. If the fingers leave the held
  range while carrying a part, the part stays attached in the Scene by
  default. On **Attach object**, you can choose to detach at the last
  carried pose if the fingers close past the range. The default is
  recommended: the option detaches while the arm is slowing down, and the
  collision check can then turn the Stop into a fault.
- Load refuses a Program that still uses the removed **Attach object**
  fields. The error names them after `supplies unknown parameters:` or, for
  `detach`, `must not contain unknown fields:`.
- To migrate a Scenario that checked for grasp loss, set the held range
  on the grip command. Remove
  `grasp_lost_translation_m`, `grasp_lost_rotation_rad` and
  `on_grasp_lost.detach` from **Attach object**. For poses of free objects,
  replace `continuous_relative_to_attached` with `continuous_unattached`
  and remove `simulation.relative_references`. See
  [Monitoring the grip](docs/authoring/GRIPPERS.md#monitoring-the-grip).
- The Isaac Robotiq 2F-140 checks for a stall over 0.5 seconds.
- The Isaac gripper bridge is now a C++ program. When you update a source
  workspace, delete the build and install folders of `manyforge_ros_bringup`
  once before building.
- A position gripper reporting a stalled action as successful under
  `driver_result` now fails the step unless it has a part-held range or
  a deployment stall window. Existing window checks still apply to steps
  without a range.
- List [perception model folders](docs/operations/DEVELOPMENT_WORKBENCH.md#model-folders)
  in `model_folders` in the v4 site settings file. The containers read
  them at the same paths. Unset `MANYFORGE_DEV_MODEL_ROOTS` and restart
  the Workbench.
- Pose estimation, collision checks and the viewer use the same simplified
  marker meshes. Repoint saved Scenarios that use the old capped marker
  to `manyforge_example_models/models/markers/marker_capped.obj`.
- Closing an ended operation is its own command, `close_operation`, between
  the Program engine and the execution host, and is no longer a recovery
  action. The execution command, its reply and the engine link have new schema
  versions, so all ManyForge processes must be of the same release.
- The same close, Resume or replan sent again while the first is still running
  is answered `operation_recovery_busy` at once, with the first one's result
  once it has ended.
- `sim_ur10e_grasp_lost_recovery` closes past the box and accepts the grip
  by the held range. Use the UR10e Isaac scene with the gripper drive limited
  to 40 N·m and the box friction set to 1.0. The recovery branch checks who holds
  the box before moving away. If the gripper still carries it, the Program
  opens the gripper and detaches the box first. If the box is already free,
  the arm can move straight to the safe pose.
- The rule in `mock_lite6_part_lost_recovery` ends when the part is placed.
  `mock_lite6_signal_moves` shows a move that blends into a signal move.
  `mock_lite6_io_nodes` resets its PLC start output at the end.
- Source model v5 exposes collision bodies on each component occurrence,
  including passive components. Update Workbench and headless together.

### Fixed

- For a custom TCP without geometry, attachment now prefers the nearest
  rigid parent body without crossing a moving joint.
- Reloading the Scene on Reset clears failed part marks. A plain Reset keeps them.
- Stopping or restarting perception in Isaac and Real takes about one second
  instead of ten. The perception container now ends cleanly instead of being
  killed. Build the `isaac-ros-perception-slim:0.5.1` image to get this.
- Stopping a component no longer raises an alarm that its process ended
  unexpectedly. A process that ends before the stop is still reported.
- Stopping a Program while it plans a straight-line move now ends the planning
  and keeps the loaded planning scene. Before, the planner could be restarted
  and the next plan had to load the scene again.
- Place planning checks the retreat with the commanded gripper opening.
  Approach and descent still use the observed grip. The opening stroke itself
  is not checked. Pneumatic tools have no commanded opening and are checked
  as before.
- The Workbench shows failed moves, pick and place plans and gripper commands
  even when the Program handles the failure. Automatic retries include the
  reason and retry count in the same warning. A blocked target appears as
  a ghost while the warning is visible, or until a pause is resolved or the
  operator hides the ghost. Manual previews take priority.
  For a failed search the warning identifies the first named blocking pair,
  including intermediate samples, and reports measured overlap when available.
- A missing camera no longer blocks Load, Prepare or Enable on Sim or Real.
  The Workbench updates stream warnings as feedback changes. Observe parts
  waits for the operator to resume once perception is ready.
- A failed plan or move could stop the Program engine when its error contained
  a joint position or other value of negative zero. The run then never ended.
- Stopping ManyForge no longer hangs for 30 seconds when a 3D view is open and the robot is still.
- Scene masks now preserve open cavities and remove old occupied cells
  touching recognized objects without expanding the clearing by sensor padding.
- Instance segmentation could report one object twice, for example under two
  classes, and ManyForge then handled it as two parts. Each object is now
  reported once.
- The Isaac ROS perception container could fail to start when optional settings
  were left empty, and kept running after its perception process had ended. It
  now starts with the defaults and stops when that process ends.
- After loading a cell with another tool on the same robot, moves with the TCP
  set to **Current** could still use the previous cell's TCP. They now start at
  the new cell's End-effector TCP.
- Starting with `--project` now accepts Scenarios with an occupancy map,
  an assistant or a data exchange component alongside ros2_control.
- In Isaac Sim, namespaced gripper bridges now load their configured joint
  mappings. The Robotiq 2F-140 requires feedback from all six joints and
  completes a command only when all six have reached their targets.
  If the fingers stop before that, it reports a stall.
- In Isaac Sim, the occupancy map stayed empty when the robot carried a gripper
  with moving fingers: ManyForge didn't publish the measured finger positions,
  so it could not remove the gripper from the camera images.
- An older recovery state of an operation could replace a newer one. This
  could make **Move until signal** fail with
  `motion_interrupt_operation_retained` (`stopped_not_closed`) after the robot
  had stopped correctly on its signal. The Kernel now publishes each
  operation's recovery state from one place.
- An ended operation is now closed on its current state: a newer reading of
  the same end no longer refuses the close and leaves the robot waiting for
  Reset.
- A Resume or a retry of a stopped move is accepted only for the recovery state
  the Kernel has published and that still holds.
- Resume is refused with `rule_holds` while a global rule still holds the
  Program. It was accepted, and the next move then failed and waited for Retry.
- Previewing a gripper command no longer changes anything in the gripper's
  recovery.
- Shutting down at the very moment a Stop or a Reset step starts no longer
  waits without end.
- A move the planner refused at once could keep its node waiting without end
  when an earlier move had ended with a Stop. The refused move is now closed on
  its own facts and the node fails with the planner's reason.
- A pose arriving while a Program latched its scene could refuse the latch with
  `scene_runtime_pose_observation_unretained`.
- A planned shutdown no longer ends with an error (exit status 74) when the
  Program engine exits before the execution host.
- Reset and the start of a run no longer fail with `scene_not_published` when a
  live pose of an object arrives just after its initial pose was restored.
- A motion whose first path failed its collision check, or an operation that
  ended with an error holding a list, could stop History and the alarms with
  `headless_operation_event_invalid`. Programs then failed or were refused with
  `operator_alarm_state_unavailable` until the Workbench was restarted. These
  records now reach History complete.
- Scenarios with the Lite gripper in Isaac Sim load again. Since 0.5.0 the Load
  was refused with `scenario_composition_refused` (`signal_recorder.rate`),
  also for `sim_lite6_pick_and_place`. A tool that uses the
  `isaac_joint_state_effort` transport can state `state_rate_hz` in its
  `lanes.isaac` row to be included in signal recordings.

### API changes

- The operator API is now `manyforge.operator_api.v2`. Clients of the REST
  API must regenerate their bindings from
  [the committed contract](docs/reference/CLIENT_CONTRACT.md).
  - Attaching a carried object no longer accepts `grasp_lost_bound` or
    `on_grasp_lost.detach`. The optional `on_grasp_lost.detach_on_overclose`
    (default false) detaches only when the fingers close past the held range.
  - The History details of `scene.carried_object_lost` have the typed `error`
    instead of `full_text`, and can have `stop_error`.
  - Scene pose errors give `actual_position`, `min_position` and
    `max_position` instead of the grasp loss pose fields.
  - `close_operation` is no longer a recovery action.
  - Responses can have 11 new error reasons, details for
    `gripper_part_not_held`, and the audit event `program_motion_failed`.
  - Planning results and History attempts can have `pick_evidence` and
    `rejected_pose`. Planning and collision errors have more detail fields.
  - New optional request fields: `vertical_alignment` on motion and pick
    references, `vertical_plane` on pick synthesis.
- The `/ws/control` messages are unchanged.

## 0.5.0 – 2026-12-24

### Upgrading from 0.4.x

- Export any History you need from the previous release before switching.
  0.5.0 opens a new History database. Keep the operation and Apply journals
  in place for their one-time upgrades.
- ROS middleware, domain and discovery are set in the site settings' `ros`
  section (`manyforge.site.v4`). The default stays plain ROS (Fast DDS,
  domain 0, whole subnet), so existing setups, Isaac Sim included, keep
  working with nothing to set. Before production, restrict it:
  `"discovery": "this_host"`, or `"listed_hosts"` with `hosts` and
  `interface` (each listed host gets a peer kit to source), and give the cell
  its own `domain_id` (see "Taking a cell to production: ROS network" in the
  workbench guide). `middleware` and `domain_id` replace exporting
  `RMW_IMPLEMENTATION` and `ROS_DOMAIN_ID` (exported values still take
  precedence).
  `config/ros/isaac_static_peers.env.sh` is removed (the peer kit replaces
  it); `config/ros/isaac_lite6_trocar_foundationpose.env.sh` is now only for
  the Isaac ROS container, not for the shell that starts ManyForge.
- Remove `disk_max_percent` from site settings. Archive old Workbench
  `motion-traces/` files outside the state root before starting 0.5.0.
- Update the PLC program and bridge mapping before using an I/O bank.
  The command and state layouts have changed. See
  [I/O bank setup](docs/authoring/IO_BANKS.md).
- A Scenario whose Program or Deployment still has the `compatibility`
  member is refused at Load as saved in an older format
  (`scenario_document_dropped_fields`). **Upgrade and load** removes it, as
  does `scripts/convert_scenarios_od369.py` for a Scenario folder or a
  `*.program.yaml` file.
- For an older Scenario, review the conversions offered by **Upgrade and
  load**. Confirmation saves a backup beside the project, upgrades the
  project in place and loads it. A conversion offer stays in the dialog.
  If there is no conversion or the upgrade fails, Composer warns you.
- Load rejects `recoverable_substitution_mode`, even alongside
  `fallback_stop_modes`. Remove the old field. To permit the former
  spring-back fallback from `soft_on_path`, specify
  `fallback_stop_modes: [spring_back_hold]` on a profile whose provider
  supports it.
- Remove `text_bytes` from a Program's `value_capacity` setting; Load and
  Apply reject it as an unknown member. Every Program value text now holds
  at most 16 KiB (16384 UTF-8 bytes). A data exchange device field used by a
  Program may declare at most `max_length: 4096`. Reset stored values
  longer than 16 KiB before the first run.
- A `scene_selection_context` key now has the fields
  `candidate_object_ids`, `scene_context_id` and `selection_request_text`;
  rename the field `scene_context_json` to `scene_context_id`. In an
  `assistant.query_model` node, source the prompt template's
  `scene_context` variable (type `scene_context`) from that field; it
  replaces the `scene_context_json` string variable of
  `select_scene_object_v1`.

### Behaviour changes

- ManyForge starts with the built-in Untitled Scenario open as an editable
  Draft, so nodes and components can be added without pressing New first.
  Nothing is applied at start. New still empties the cell and replaces what is
  open.
  Save As before the first Apply saves the empty Scenario and, as after New,
  asks first when the Drafts hold unapplied edits.
- Apply (Deployment and Program) and Save accept an empty Program (no nodes,
  no Scene content), so a robot can be added and applied before any node is
  written. Applying an empty Program removes the applied Program; Execute
  stays unavailable until one is applied. A Deployment Apply with an empty
  Program also empties the Scene, as New does, and its confirmation names
  attached parts; a Program-only Apply keeps the Scene. An unfinished
  Program is still refused.
- A component's start could wait about a second for ROS discovery on a host
  with default UDP buffer limits (seen once in 60 Applies: host-wide
  `UdpRcvbufErrors`, and a 1.136 s wait that matches one lost endpoint-discovery
  sample re-sent on Fast DDS's 1 s heartbeat). Packet loss is suspected; larger
  socket buffers mitigate it. The generated Fast DDS profiles (the plain
  ROS default included) ask for 4 MiB send and receive buffers, the generated
  scoped Cyclone DDS profiles for a 4 MiB receive buffer; raise
  `net.core.rmem_max` and `net.core.wmem_max` on the host to let them take
  effect (see "Host UDP buffers" in the workbench guide). Start-up adds a
  note to the `ROS:` line when the limits are smaller, and never refuses.
- **Program and Deployment compatibility labels removed.** The hand-written
  Program `compatibility` (`assistant`, `requires`, `tags`) and Deployment
  `compatibility` (`provides`, `tags`) are gone, with their Program settings
  and Deployment editor fields. What a Program needs is checked against the
  cell itself at Apply. A Program with assistant nodes needs a Deployment
  with an assistant; otherwise Apply refuses it with
  `program_assistant_unavailable`.

- **ROS network settings.** One `ros` section in the site settings
  (`manyforge.site.v4`) chooses the ROS middleware (`middleware`:
  `fast_dds`, `cyclone_dds` or `zenoh`), the domain (`domain_id`, 0 to 232)
  and how far ROS discovery looks for partners (`discovery`; it is not
  access control):
  - `ros_default` (the default) is plain ROS: no generated discovery
    profile, subnet-wide discovery as before. Existing setups, Isaac Sim
    included, work with nothing to set. With Zenoh, other machines reach the
    cell only once their router is connected to the cell's.
  - `this_host` keeps ROS on this host (loopback).
  - `listed_hosts` limits ROS to this host and the `hosts` over `interface`;
    ManyForge writes a peer kit for each listed host (`ros.env.sh` and the
    middleware's file) to copy there and source.

  The generated configuration is made once at start-up and is the same for
  the cell's ROS processes, its component containers and the optional medkit
  sidecar. With Zenoh, the cell runs its own router. The start-up `ROS:`
  line, `status` and **ROS network** in Composer's run information show the effective
  middleware, domain and discovery; with the default, the start-up line adds
  a note to restrict it for production. `RMW_IMPLEMENTATION` and `ROS_DOMAIN_ID`
  set in the launching shell override the middleware and the domain of the
  site settings without making the setup manual; any of the discovery
  variables (`ROS_AUTOMATIC_DISCOVERY_RANGE`, `ROS_STATIC_PEERS`, profile
  files, ...) takes precedence over the generated discovery and is shown as
  manual. Manual settings are kept as they are: they are not generated
  into every component container. Before production, give the cell its own domain and restrict
  discovery ([Taking a cell to production: ROS network](docs/operations/DEVELOPMENT_WORKBENCH.md#taking-a-cell-to-production-ros-network)).
- **History records changes and counts repeats.** An attempt that waited
  for nothing is recorded only when its outcome differs from the same
  node's previous recorded attempt in the run (result, error, the values it
  read, a Timer's duration); an identical repeat is counted on the node
  (`program_node_counts`) instead. This covers a check, a value write that
  left the value as it was, a wait already met (a value wait whose
  condition held, an input wait whose input already held when the execution
  host armed the watch) and a Timer that ran its whole duration, success or
  failure. Always a full record: an attempt that took time (a wait that
  waited, a motion) or acted (an I/O write or read, a request to a device,
  a value write that changed the stored value), and every attempt held by a
  Halt or a Stop, or ended by a Stop, an interruption or an operator
  action. A held or interrupted attempt always gets its full row, a Timer
  or an input wait included. Before, every successful instant node and its
  failed checks were counted whatever the outcome. See
  [History coverage](docs/operations/HISTORY_COVERAGE.md).
- **"History fell behind" alarm.** When History's queue fills, the disk
  alarm now says that records arrived faster than they were written and
  names both causes: the disk may have stalled, or the cell is recording
  faster than History can write. It clears once the queue is written.
- **Starting a cell.** The launcher prints each startup phase as it happens.
  The source-built Lyrical image provides Fast DDS (default), Cyclone DDS
  and Zenoh. Choose the middleware in the site settings' `ros` section (or
  set `RMW_IMPLEMENTATION` before startup) and use the same middleware and
  ROS domain across the cell. See
  [ROS middleware and discovery](docs/operations/DEVELOPMENT_WORKBENCH.md#ros-and-dds).
- **Changing Scenarios.** Load applies the differences in one operation.
  It disables enabled components first. Unchanged live components can stay
  installed, including faulted ones. A retained Mock robot keeps its joint
  positions. If a retained component cannot be disabled, installation
  stops. A refusal before any effect leaves the current cell intact.
  Check preparation results in Components before enabling motion.
- **Controller startup.** Each ros2_control component starts loading its
  controllers once per launch at installation. Prepare and xArm Connect
  use that result. Stop interrupts their wait without cancelling the
  controller load. Arm controllers stay inactive until Enable. A failed
  load appears on the component. Recover or Apply restarts the failed
  launch. An unanswered service request is never automatically repeated.
- **Program values.** One text holds at most 16 KiB (the texts of a list
  together). A longer write, including a model answer, is refused with
  `program_value_capacity_exceeded`; keep long content in History, a file
  or a scene resource and pass its identifier. **Build scene selection**
  no longer writes the candidate list into the Program value: the model
  service keeps it for the run under `scene_context_id`, and Query model
  and Validate scene selection read it there. Each build records a summary
  in History (`program_scene_selection_build`: request, candidate ids,
  Scene revision, digest of the list) whatever the audit settings; a build
  whose candidate ids together or request exceed 16 KiB fails with
  `program_value_capacity_exceeded`. If the model service no
  longer holds it (for example after a restart during the run), the step
  fails with `selection_context_unavailable`. Writing a key checks its
  frame restrictions and referenced Scene resources immediately. A manually entered persistent
  pose may use an existing target frame allowed by the key. Clear stored
  values updates all writable persistent keys together.
- **Model-attempt receipts.** The receipt of `POST
  /api/program/model-attempts` is now
  `manyforge.program_model_receiver_commit.v1` and names the committed
  record in `record_id` (was `model_attempt_id`).
- **Stop and Reset.** If a replacement goal is rejected, Stop still
  addresses the previous live goal. Reset waits for evidence that motion
  has stopped before releasing it. If the Stop outcome is unknown, the
  reported cause includes the execution host's error.
- **I/O timing.** When two writes to the same output fall in one send
  period, only the last value is sent. Use PLC logic for fast pulses and
  latch brief input edges at the device. A Stop withdraws unsent writes.
  A write already sent completes with its actual result. An unknown
  outcome can mean the device already acted. Check the device before
  issuing another command.
- **Recovery after shutdown.** The previous-session report is now
  `manyforge.workbench_previous_session.v5`. It uses the
  operation journal to identify unfinished work. History records the report.
  There is no separate
  Program cycle journal.
- **Blends.** A blend corner is a smooth curve inside the zone, using at
  most half of each move; a reversal turns inside the zone (use zone 0 for
  the exact point). Move until signal and moves with a contact collision rule
  can blend. A blend is no longer refused because of the speed override.
  See "Changed" and "Fixed".
- **I/O.** Besides the timing above: the command and state layouts of an I/O
  bank changed (update the PLC), a write proven not applied fails
  instead of ending unknown, an unanswered xArm output write ends unknown and
  is never resent, and every I/O device counts and reacts to output
  anomalies (`output_overwritten`, `wrong_io_seq_number`,
  `output_externally_set`). See "Added" and "Changed".
- **History and disk.** History starts empty (`history.v11.sqlite3`) with
  five retention classes, each with its own byte budget, and a hash chain
  you can verify with `history verify`. The disk percentage cap
  (`disk_max_percent`) is gone. Signal recordings around a Stop or fault
  replace the motion-trace files (`motion-traces/`, removed).
- **Errors and alarms.** New refusals: `program_value_capacity_exceeded`,
  `selection_context_unavailable`, `program_assistant_unavailable`,
  `scenario_document_dropped_fields` (an old-format Scenario until **Upgrade
  and load**) and the "History fell behind" alarm (above). Retired:
  `execution_event_subscription_overflow`, `historian_query_budget_exceeded`
  and the motion-trace file codes. A Deployment with the I/O setting
  `output_source_ack_timeout_s` is refused at Load (use
  `output_service_lost_after_s`).
- **Stop.** A Stop that arrives just before a planning call cancels it, and
  a cancelled plan no longer restarts the planner process, so a Stop's planning starts
  without rebuilding the planner scene. A replacement goal that is rejected leaves Stop
  addressing the previous live goal (see "Stop and Reset").
- **Removed.** The Program and Deployment `compatibility` labels, the
  Program `text_bytes` setting, `recoverable_substitution_mode`,
  `disk_max_percent`, the motion-trace files, `config/ros/isaac_static_peers.env.sh`,
  `POST /api/execution/history/apply-outcomes` and the separate MCP read
  groups (see "Breaking changes").

### Added

- **ROS network settings.** The site settings' `ros` section (schema
  `manyforge.site.v4`: `middleware`, `domain_id`, `discovery`, `hosts`,
  `interface`), the per-cell Zenoh router, the peer kits for listed hosts,
  the start-up `ROS:` line and note, and **ROS network** in the run
  information (**i** next to **Reset**); see
  "Behaviour changes". `GET /api/site-settings` (and its MCP read tool)
  returns the site settings, with the section as `ros`. A guide checklist,
  [Taking a cell to production: ROS network](docs/operations/DEVELOPMENT_WORKBENCH.md#taking-a-cell-to-production-ros-network),
  covers restricting a cell. To run `ros2` tools against the cell, load the
  cell's own settings from `current/ros-discovery/cell.env.sh` in the state
  folder ([Troubleshooting](docs/operations/TROUBLESHOOTING.md)).
- [Troubleshooting](docs/operations/TROUBLESHOOTING.md#everything-goes-stale-for-seconds-at-a-time-jetson-nvme-stalls)
  explains the Jetson NVMe stall (components and the Manager can go stale
  for up to about 30 s, with `nvme ... timeout` in the kernel log): its
  cause, what ManyForge keeps doing meanwhile, and a candidate workaround
  (`nvme_core.default_ps_max_latency_us=0`; verify no recurrence).
- The 3D view's point cloud has a rate setting (Viewer settings, Display;
  default 5 Hz, never above the robot update rate). A point-cloud source
  reading a RealSense camera component's cloud turns the driver's point cloud
  on only while a viewer shows it; no setting is needed.
- [Data exchange](docs/authoring/DATA_EXCHANGE.md) lets a Program request
  a named operation on an external device and read its results into keys.
  A cell can run a Program using data exchange, waits and logic without a
  robot controller.
- [Bin picking](docs/authoring/BIN_PICKING.md) adds **Observe parts**,
  **Select next part** and **Mark part failed**. A Program can observe
  parts without a robot. Try `examples/mock_lite6_bin_pick_parts.scenario`.
- Guided hand-eye calibration starts from an enabled colour camera.
  Preview the poses, run the calibration Program, review the result and
  stage the camera attachment calibration in the Deployment Draft.
- `history export` writes NDJSON over HTTP or from a local History file.
  `history verify` checks the retained hash chain and reports gaps. See
  [Observability](docs/operations/OBSERVABILITY.md).
- **Operator clients.** A guide for building a panel or gateway
  ([Operator clients](docs/operations/OPERATOR_CLIENTS.md)) and a small
  working client, `examples/runtime_client`, with its test.
- `GET /api/error-catalog` serves every catalog text (code, compact text, full
  text) so any client shows the same error texts as the GUI.
- Composer serves `GET /api/cell/authoring-admission`, the read that Headless
  already served, so scripts need only Composer's port.
- The alarm items of `GET /api/execution/alarms` have a typed schema in the
  published contract.
- **Check object** (`scene.check_object`, Scene): asks the Scene once whether
  one object is absent, free or carried, optionally carried by a given
  target, and succeeds in the chosen states (`succeed_when`). The object may
  come from a key. Another state fails it with `scene_object_not_matched`
  ("Object not as expected"), naming the object, the state found and, when
  carried, its carrier. A failed or refused read fails the node with its typed
  cause and is never taken as "absent". It reads the run's own earlier scene
  changes. Composer shows a list of enum values, such as `succeed_when`, as
  checkboxes.
- Follow committed History through the Manager status v5 watermark and the
  exclusive `after_sequence` cursor. Pages report retention gaps and the oldest
  retained sequence. Workbench Follow no longer polls every two seconds.
- Read the resolved inputs of a finished, recorded Program node attempt at
  `GET /api/program/runs/{program_run_id}/node-attempts/{node_attempt_id}/inputs`.
  History keeps the values used by the attempt, including the origin of each
  sourced parameter. The read never evaluates the Program again.
- ros2_medkit runs beside ManyForge in one optional container (compose
  profile `medkit`, `Dockerfile.medkit`): medkit's gateway and fault manager
  with ManyForge's bridge. The bridge follows the control WebSocket
  read-only and reports each component fault (CRITICAL) and active alarm
  (severity from its priority) to medkit, raised as FAILED and cleared as
  PASSED, under the component it concerns. Each fault code is scoped by its
  entity, and its description carries the History record. The bridge
  reconciles with medkit on each connect, writes the gateway's entity
  manifest from the applied cell and starts the gateway again to read it (an
  Apply that changes the cell closes the gateway's connections for a moment;
  medkit's faults stay), and publishes per-entity configuration topics
  (latched, at Apply) and state topics (on change, while subscribed) as JSON
  with a schema id. The container is the released ros2_medkit 0.7.2 image
  plus the bridge. The gateway binds 127.0.0.1 and refuses every write. See
  docs/operations/ROS2_MEDKIT.md.
- `GET /api/observability` lists every GET route with its content kind and
  MCP read tool; the MCP adapter has one generated read tool
  (`manyforge_read_<path words>`) for each JSON or image route.
- `GET /api/versions`: the running software version (the `VERSION` file) and,
  in a built image, the image's version, revision and base image. The Headless
  API and the MCP server report the running version, not a fixed one.
- `GET /api/execution/global-rules` and `GET /api/execution/operation-progress`
  serve the control session's `global_rules` and `operation_progress` over
  REST.
- A move stopped by a controller fault names the controller's code
  (`vendor_code`, e.g. xArm `C23`) in its terminal error's details, next to the
  controller's text.
- The assistant audit's `tool_call` row of a committed Draft edit names the
  ids it touched (`touchedIds`).
- The operator routes (tagged `headless-runtime-client`) and the `/ws/control`
  messages are a committed client contract:
  `docs/reference/client_contract/operator_openapi.json` and
  `control_protocol.schema.json`, generated by `scripts/regen.py`. Within one
  schema version changes are additive; a breaking change needs a new version
  and an "API changes" entry here, and pull-request CI flags one without them
  ([Client contract](docs/reference/CLIENT_CONTRACT.md)).
- Site setting `client_origins` (schema v3, default none) lists additional
  browser origins that may call Composer and open `/ws/control`.
- An opt-in automatic start after a host reboot with a chosen Scenario loaded,
  a systemd unit that runs `./manyforge run --project`; nothing moves until
  Execute ([Start after a host reboot](docs/operations/START_AFTER_REBOOT.md)).

- I/O anomalies: every I/O device counts `output_overwritten`,
  `wrong_io_seq_number` and `output_externally_set` in read-only Program keys
  `io_anomaly.<component_id>.<anomaly>` (reset at run start, also readable by
  Deployment rules), records them in History (one record per anomaly and
  output per second, with a count) and reacts as the device's
  `anomaly_reactions` setting or the write node's override says: `record`,
  `alarm` or `fail_node`. See
  [I/O in ManyForge](docs/reference/IO_ARCHITECTURE.md).
- **Set output** and **Set outputs** take `automatic_retries` (0 to 10,
  default 0, for writes the device did not apply) and `anomaly_reactions`.
- I/O banks take a `send_period_factor` setting (1 to 10, default 1).
- Operator mark for signal recordings: `POST /api/execution/signal-recordings/marks`
  with `{reason}` (1 to 256 bytes), the MCP tool `manyforge_kernel` action
  `mark_signal_recording`, and a Mark button with a reason field in the History
  panel toolbar. The mark starts a recording; the recording follows once its
  window has elapsed. Each mark writes a `command_finished` History record
  (`signal_recording_mark`) with its caller. A host without a recorder refuses
  the mark with `execution_ordinary_command_unsupported`.

### Breaking changes

- MCP reads use the dedicated tools listed by `GET /api/observability`. Grouped
  tools offer POST actions, and groups that offered only reads have been removed.
- Removed the retired digest-to-ROS diagnostics bridge and its fault taxonomy.

- The MCP adapter is on by default; Composer's `--no-mcp-http` turns it off.

- `manyforge_medkit_adapter.forwarder` (the fault latch and PASSED healing
  stream) is removed: ManyForge's own fault and alarm owners decide when a
  fault is raised and cleared, and medkit is configured to follow them.

### Changed

- The Motion panel is now in the bottom left corner of the 3D viewer and the
  Program panel in the bottom right, on every window width. They were near the
  middle on wide screens.
- The Program tree places nodes stacked in the same branch closer together,
  so more of it fits on screen. Nodes placed by hand keep their position.
- With Zenoh and the `this_host` or `listed_hosts` discovery, the cell and
  its peer kits set only the mode, the router addresses, multicast scouting
  and shared memory, through `ZENOH_CONFIG_OVERRIDE` (`ros_default` uses
  rmw_zenoh's own defaults); everything else is rmw_zenoh's own default
  configuration. The kits no longer ship Zenoh configuration files.
- The point cloud and the occupancy map are requested separately: showing
  one no longer starts the other's source. The Composer's point-cloud
  status is `manyforge.viewer_pointcloud_status.v4`, with
  `points_demand_active`, `voxels_demand_active` and `points_rate_hz`.
- Move until signal can now carry a blend zone, and a move can blend into a
  Move until signal. The first move's signal rule watches until the hand-over
  and the next move's rule from then on, with the same or another signal. A
  trip before the hand-over stops the robot and the next move does not start.
  Without a trip the first move ends `no_signal_trip` at the hand-over and the
  Program continues without stopping. The zone takes effect only when
  `on_no_signal` is `success` and `stop_pose_key` is omitted; Probe search
  never blends. The `target_arm` request carries the Mock lane input script
  of a blended-into Move until signal (`mock_simulation`).
- A move with a contact collision rule can now blend, and a move can blend
  into one. Collision and contact rules switch at the hand-over: the next
  move's rules govern the joined path once the controller accepts it, with
  its contact window measured over its own part. Two moves with different
  collision rules no longer fail to join for that reason. The property
  editor now also notes a zone that cannot take effect because another
  robot's move comes first, or because the next move is a Move until signal
  or Probe search.
- A blend corner is now a smooth curve inside the zone that uses at most half
  of each move. The robot never moves backwards, a straight continuation
  stays straight, and the speed changes smoothly from the first move's speed
  to the next move's without exceeding the faster of the two. Over the corner
  the speed and acceleration limits pass from the first move's to the next
  move's along the same curve as the position. It slows below
  both only where the curve or the acceleration limits require. A reversal
  turns around inside the zone; use zone 0 to reach the exact point. Joint
  acceleration limits and tool speed caps always hold, and a jerk limit
  applies only if the robot defines one. If a corner cannot be made, the
  first move stops at its target and the reason is shown.
- A cancelled plan no longer restarts the planner process. The planner stops
  within one search or shortcut iteration or IK attempt (RoboPlan patch
  0020), answers the cancel and stays ready, so a Stop's planning after a
  discarded preparation starts without rebuilding the planner scene. The
  process is still ended when it does not answer a cancel within 250 ms,
  misses a deadline while planning, or fails.
- Planning and IK calls are cancelled through a stop token passed with each
  call. A Stop that arrives just before a planning call starts now cancels
  that call instead of letting it run its full budget, and never reaches a
  later call.
- An overwritten output write normally succeeds with `superseded`. A
  configured `fail_node` reaction can fail it instead. Only a proven
  `io_output_not_applied` failure qualifies for automatic retry. A device
  refusal and an unknown outcome do not. For a bank, update only the
  addressed outputs and clear each refusal bit only on a new write to
  that output. Sequence numbers wrap from 65535 to 0. The device ignores
  a repeat of the last applied sequence and rejects any other unexpected
  number. A write proven not applied now fails instead of ending unknown.
- **I/O bank wire format (breaking):** `IoBankCommand` is `uint16 seq` with
  `value[64]` and `mask[64]`. `IoBankState` adds `seq_errors`,
  `seq_error_expected`, `seq_error_received` and a `device_code` per output,
  and drops `applied_result`. The device applies commands only in numbered
  order. Update the PLC code as in [I/O banks](docs/authoring/IO_BANKS.md).
- On the Mock and Isaac lanes, writes are paced at the real device's send
  period and grouped as on the real lane. A device without a real lane
  uses a 10 ms period.
- xArm output writes: the controller's answer decides the result; the 10 s
  call limit is removed. An unanswered write ends unknown and is never
  resent.
- ROS SetBool outputs: a write already sent ends with the service's answer
  after a Stop. ros2_control GPIO outputs without a state interface end with
  the detail `effect_not_observed`. The output was sent, but its physical
  effect is unconfirmed.
- A Deployment carrying the I/O setting `output_source_ack_timeout_s` is
  refused at Load; the setting is `output_service_lost_after_s`.
- A Program's AI model query is checked at Apply for assistant settings,
  alias, prompt template, output key and confidence; Execute no longer
  refuses it.
- The error code `execution_event_subscription_overflow` and the reasons
  `subscriber_fell_behind` and `assistant_pair_missing` are retired.
- The application end's `history_delivery` names the execution host's failed
  final export as its own cause, `host_final_export_failed`. A record Headless
  loses before History stores it is recorded as `writer_loss` with Headless's
  own cause; a stop with no Headless writes connection records no History
  delivery failure for Headless.
- Every History export is recorded as `history_exported`, including the debug
  export and the MCP debug-export tool; its `filters` are typed members, one
  per filter field.
- The Manager's stop confirms that a signal recording saved at execution-host
  shutdown is complete in History; a missing segment is recorded as
  `history_delivery` `writer_loss`. History's clock-change watch fails
  History's start when its timer cannot be set.

- **Breaking:** the disk percentage cap is removed. The site settings member
  `disk_max_percent` is gone; a site file that names it is refused as an
  unknown member (delete the line). The variable
  `MANYFORGE_LOG_EVIDENCE_MAX_DISK_PERCENT` is no longer checked either.
  Each writer keeps a fixed byte budget; the disk ManyForge needs is the sum
  of those budgets plus the always-free space (`disk_always_free_bytes`,
  default 10 GB, and `disk_machine_minimum_bytes`), both unchanged.
  Pruning while running now acts only when free space is below that limit.

- **Breaking:** an application stop keeps Headless running until the
  Manager's History holds every operation record the execution host's
  journal kept, then stops it; a stop that cannot confirm this is
  incomplete. The Manager's `application-end.json` is
  `manyforge.application_end.v2` with `history_delivery` (null, or the typed
  cause: `peer_exit`, `chain_break`, `writer_loss` or `forced`). The Manager's
  History link is `manyforge.history_command.v2` and the execution event
  stream schema version 3.
- **Breaking:** the History file is `history.v11.sqlite3` and starts empty.
  History of 0.4.x (`history.v10.sqlite3`) is not read or converted; it stays
  on disk unopened and is listed in the History retention notes. History now
  has five retention classes, each with its own fixed byte budget: routine,
  important, node attempts, change log and signal recordings. A class prunes
  only its own records, oldest first, and the retention status counts what was
  pruned for each. A batch that holds a change-log record is synced to stable
  storage when it commits. The History file is at most 8 GiB; the class record
  byte budgets are store configuration (change log 512 MiB, signal recordings
  256 MiB, the events split 62/16/22 over routine, important and node
  attempts).
  ManyForge needs about 20 GB of disk for its data (History up to 8 GiB, the
  10 GB that always stays free, and the rest).
- A re-Apply finds an applied document's segment History already keeps by its
  `<digest>/<index>` key. A signal recording's rows are never part of a
  failure capture; its header opens one for the event rows around it. A
  failure capture's page ends at the capture's oldest row.
- **Breaking:** the Manager writes the `apply_finished` History record of every
  Load, New, Apply and Revert itself (component `manyforge.manager`, payload
  `manyforge.apply_record.v1`, naming its caller), so it no longer depends on
  the client that submitted the Apply. The Composer no longer posts its own
  terminal: `POST /api/execution/history/apply-outcomes` is removed. The
  Manager commands are `manyforge.manager_command.v6`: `apply` and
  `POST /api/manager/apply` carry a required `apply_kind` (`load`, `new`,
  `apply` or `revert`) and the request's `attribution`. The Manager's Apply
  journal is schema version 28: each Apply records its kind and its caller
  (transport, assurance, principal, client address); a 0.4.2 journal is
  migrated once, a development v26 or v27 journal is refused.
- The documents an Apply puts in force (Deployment, Program, preparation
  receipt) and the site settings are kept in the History change log by the
  digest of their bytes (`applied_content`, `applied_content_segment`, 144 KiB
  raw per segment), once per digest and as long as a retained Apply record
  names them. The Manager also records its start (`application_started`) and
  a set of the system clock (`system_time_changed`).
- **Breaking:** the execution host's signal recorder replaces the motion
  trace capture. It keeps a fixed RAM ring per producer, sized when the
  component is adopted: each arm's controller state, Stop instants, the
  published speed override, each gripper's feedback (with `ros_gripper_command`
  grippers, from the action feedback) and each I/O component's observed signal
  changes; gripper and I/O sections keep each signal's value at the window's
  start. A Stop the backend applies (its cancel or replacement goal; a Kernel
  motion takeover is not a Stop), a goal that ends aborted, rejected or
  unknown (its controller went away), a component entering an e-stop, a
  protective stop (a safeguard stop included) or another fault, and an
  operator mark each start a recording: 10 s before and 2 s after the first
  trigger, at most 4 MiB, with later triggers inside the window joining it
  (at most 32 listed). The host writes it to History as one
  `signal_recording_saved` header (window, triggers, layout of the packed
  little-endian rows, coverage) and its `signal_recording_segment` rows
  (144 KiB raw each), keyed by `signal_recording_id`; History keeps at most 64
  recordings and prunes whole recordings, oldest first. A recording still
  waiting for its tail when the host stops cleanly is saved at once, marked
  `truncated_tail`, and the Manager's stop confirms it is complete in History.
- Removed: the automatic motion-trace file after a failed motion or an
  escalated Stop, the motion-trace file store (`MANYFORGE_MOTION_TRACE_DIR`,
  `current/motion-traces/`) and the `motion_trace_captured` History activity.
  The debug export still carries the volatile motion trace inline, and the
  debug bundle no longer collects `motion-traces/`. The Workbench state root
  no longer keeps `motion-traces/`: remove it before the first 0.5.0 start.
  The error codes `motion_trace_file_invalid`, `motion_trace_file_unavailable`,
  `motion_trace_store_full` and `motion_trace_store_unavailable` are retired;
  `motion_trace_store_busy` now means another read of the motion trace is
  still running.
- The operation journal's prepared row records the resolved goal in its base
  frame (the journal's frame reference `{type, id, pose}`, cell frame
  included), the planner start state and the planning attempt index.
- Every History row carries a hash-chain link (`chain_previous`, `chain_digest`);
  `history verify` checks every retained row and accounts for the holes pruning
  left. `history export` selects a retention class, a signal recording or a
  failure capture, starts its output with a header line (selection, chain check,
  pruning status) and its rows carry their chain link; the History export
  route's first page records one `history_exported` row. New operator page:
  History coverage.
- **Breaking:** a History page reads at most 20000 rows below its cursor
  instead of stopping after 100 ms. A page that reaches that bound before it
  holds its limit is `truncated` with `next_before_sequence` set, and may be
  short or empty; follow `next_before_sequence` until `truncated` is false.
  The error code `historian_query_budget_exceeded` is retired.
- **Breaking:** the History retention status is schema
  `manyforge.historian_retention.v6` and lists five partitions (the change log
  and signal recordings are new). Capture evidence reports earlier context
  pruning separately from missing sequences in its range. The admitted-speeds
  reply is schema `manyforge.program_run_admitted_speeds.v3` and carries
  `truncated` and `next_before_sequence`: its scan stops after 4 pages, empty
  pages counted, and the cursor says where History continues. The debug export
  counts every page the same way against its limit.

- Every request is attributed the same way end to end: its transport (`http`,
  `ws`, or `mcp` for an AI assistant or other MCP client), its assurance
  (`unverified` unless a configured trusted adapter named a principal), its
  principal and the client's network address. The operation journal's rows,
  History's records and the operator-alarm records carry it in one `caller`
  shape; the alarm record's adapter id and transport kind are gone. The
  client address never counts toward the replay identity of operations,
  controls or Stops. Composer no longer reads `X-ManyForge-Transport` or
  `X-ManyForge-Client-Address` from clients; the MCP adapter hands its mark
  and the MCP client's address to Composer in-process.
- The operation journal is version 27 (client address in operation, control
  and Stop attribution; integer UTC times; three optional diagnostic members
  of prepared-motion rows). A 0.4.2 (v24) journal is migrated once; every
  other version is refused.
- Deployment intent v4 stores the selected lane separately from the settings
  saved for each lane. Use Scenario Upgrade on older Scenarios. The
  `lane_blocks` step moves existing settings into their lane blocks and
  preserves the selected lane.
- History times are integer UTC nanoseconds: every event's `occurred_at_utc_ns`
  and the time members of its records (`started_at_utc_ns`, `first_lost_utc_ns`,
  the previous-run report's `reported_at_utc_ns`, ...) replace the ISO text
  `occurred_at_wall`, `started_at_wall`, ... The REST and MCP interfaces are
  unchanged: they still publish the `*_wall` members as ISO-8601 text.
- The operation journal stores each row's wall time as integer UTC
  nanoseconds (`occurred_at_utc_ns`), no longer as ISO text, and the
  execution event stream carries it the same way; a 0.4.2 journal is
  converted once, on the first open.

- The Manager status stream is `manyforge.manager_status_stream.v5`.
  Scene changes include the client address. History publishes its
  committed sequence so clients can request only newer records.
- History closes without forcing a write-ahead log checkpoint. Use
  History export to take a copy of the records.
- A shortened process fault keeps the exception and marks the cut.
  History records the retained launch output separately from the
  shorter component alarm.
- Control clients can use the error code, reason and typed details
  instead of parsing a displayed message. If Composer cannot read a
  command receipt, it marks delivery of that command unconfirmed.
- Each start of a component's controller launch, including a driver restart,
  runs its controller manager under a name of its own:
  `/manyforge/<component>/controller_manager_g<N>`, N counting the
  component's starts since the execution host started. A launch kept across
  a Load keeps its name. The current name is in the execution host's log
  (`controller_manager=`); `ros2 control` commands need it with `-c`.

### Fixed

- A blend was sometimes missed when the next motion was prepared in the
  moment between a motion's start and the sending of its goal to the robot
  controller. The preparation now waits for the goal to be sent. If the
  motion before it ended, was not sent or is being stopped, History names
  that reason
  (`preparation_source_ended`, `preparation_source_not_sent`,
  `preparation_source_stopping`) and the motion, instead of
  `prepared_execution_stale`.
- Work handed to a scheduler lane just as it went to sleep could wait for the
  lane's next timed task. Rarely, a robot's controllers then started loading
  late or not at all. The same wake serves xArm reports and I/O.
- Closing a component just as its controllers started loading no longer leaves
  that load unfinished.
- After a blend, the collision lookahead stayed off for the rest of the joined
  motion, and in rare cases it stopped the robot with
  `runtime_collision_fault` (`progress_cursor_invalid`) without a collision. It
  now starts at the joined motion's first position report. The check of the
  robot's current position ran throughout.
- A Program that observed parts right after its Mock perception component
  started could fail with `pose_not_in_cell_frame`. The Mock now waits up to
  5 seconds for the position of its camera.
- Right after a Reset, Execute could be refused with "authoring not ready"
  although readiness said `can_execute`: the cell accepted a new run only at
  the Manager's next heartbeat, up to 0.25 s later. The Manager now passes the
  idle Program on at once, and `can_execute` is true only when the cell accepts
  a run; until then the blocked reason is `cell_admission_pending`. **Activate
  and execute** waits for it.
- Reset could stay at "resetting" without end after a Program with blends,
  until ManyForge was restarted: rarely, the motion that ended in a blend was
  never released.
- On a host whose Linux kernel is older than 5.11, or whose Docker blocks the
  `epoll_pwait2` call, the Program Runner kept one CPU core fully busy while it
  had nothing to do. It now sleeps on every supported kernel. If its wait
  fails, it reports an internal error instead of retrying without end.
- `./manyforge stop` and `./manyforge collect` use the image of the existing
  container. After `./manyforge run <image reference>` they looked for the
  image of the folder's `VERSION`: without it, `stop` stopped ManyForge but
  failed to keep the evidence and left the container.
- When the Program Runner failed or lost its model link in the first moments
  of a run (before the Manager's next check, up to 250 ms), the run ended as
  failed but the "program runner lost" alarm and the Stop that goes with it
  were missing. Both now follow for every run.
- Stop now brakes smoothly on the path during straight constant-speed moves.
  The planned positions did not quite match their velocities between path
  points, which read as too much jerk, so the smooth Stop was refused and the
  hard stop was used instead. A Stop in the first moments of such a move can
  still use the hard stop. Where a joint limit slows the move, its duration
  can change slightly. Needs a new ROS image (RoboPlan patch 0021).
- ManyForge ended itself when it stopped a robot because its position
  feedback was lost or its collision checks had stopped: the Stop's error
  could not be sent. It is now reported and the application keeps running.
  A motion cancelled before it was sent could do the same. An error that does
  not fit its message format is now logged
  (`manyforge_typed_error_schema_mismatch`) and sent by its code.
- A Program could stay "running" for good after ManyForge stopped its robot
  because the robot's state was lost: a move with automatic retries never
  got its result. The move now fails with that cause, and the run ends.
- **Resume works after every kind of Stop.** After a Stop that ended with the
  hard brake, Resume of a straight-line move was refused
  (`operation_recovery_invalid`), because the position on its path was
  unknown. Resume now always plans from where the robot is; the points of a
  longer path that it already passed are skipped. A refused Resume names its
  actual reason.
- **Resume after a change of the Active TCP.** A stopped move that uses the
  Active TCP was refused (`program_motion_continuation_mismatch`) after
  "Resume with the new TCP?". It now continues with the new TCP to the same
  remaining targets, planned again from where the robot is. A move with a
  fixed TCP keeps that TCP.
- **A camera or its bracket is no longer shown as the robot's tool.** With a
  camera on the flange, or a gripper on the D435 bracket, a robot's page in
  Components named the camera or bracket as its tool and TCP, and could warn
  that Programs can't run. It now shows the gripper. Motion always used the
  right TCP.
- **History covers what was only in a log, or nowhere.** It now records:
  - every time the cell is blocked and released, with the times and causes;
  - alarms for a component's e-stop, a component that is offline and a Program
    engine that stops answering, raised again if the alarm list was full;
  - why ManyForge ended or could not start, what the end left open, and files
    removed to free disk space;
  - refused and failed commands (Scenario Load, New, Apply, Revert, Save,
    component actions, Scene preparation, Mock inputs, hand-eye solves) with the
    cause and who asked. Repeats are one record at the start and one with the
    count; malformed or oversized requests are counted per client and minute;
  - an Apply that finished late, and accepted commands that failed later;
  - why a blended motion stopped instead of blending, and why a motion was
    planned again;
  - component and driver processes that ended, were killed or were restarted,
    a planner process that ended, and a controller that ran late;
  - blocked I/O inputs, I/O rules that could not be evaluated and late collision
    checks: the first one, and its end with the count.
- I/O interrupt rules with a time limit are evaluated again one second after an
  evaluation failed. Before, the time limit was not checked again until the next
  input change.
- Records that the execution host could not deliver to History raise "History
  records lost" and are counted once, also after the execution host restarts.
- The Program engine sends its last records before it ends. What it cannot send
  is counted in the log.
- **History says why a Stop ran differently than asked.** A completed Stop now
  records each Stop stage that could not be carried out with its full error, a
  Stop mode that was replaced by another one, and a hard stop that used the
  controller's cancel instead of its brake. The History detail shows one line
  for each.
- A move right after another on the same robot could be refused as busy
  (`participant_engine_busy`), mostly on a loaded machine. A move's node now
  ends when its robot is free for the next one; if freeing it fails, that
  node reports it.
- **Plan pick sequence and Plan place sequence work with a gripper.** Planning
  always failed with `motion_preview_engine_changed` when the gripper was a
  component of its own, as in the bin picking and vision picking examples.
- A move stopped by a component fault names the component and its fault, for
  example "lite6: Connection lost". **Open robot recovery** puts the focus on
  **Reset operation**, also when Robot control is already open.
- Program **Reset** also clears a stopped manual operation, which otherwise
  keeps the cell blocked. Its window names the operation and leads to **Reset
  operation**, which clears only that. **Reset operation** in Robot control is
  now orange.
- After a robot's controller process ended during a move, **Recover** and
  **Enable** bring the robot back; Enable failed every time before, because it
  waited for the ended process. **Load**, **New** and editing work again once
  such a move was reset.
- A refused motion preview says why, for example "Planning failed: Goal pose is
  in collision". It showed "headless API returned HTTP 500". A goal that is
  only closer than the clearance is now named as that, not as a contact.
- Robot control works again while a Program run is held. It showed "Manual
  control unavailable" with an invalid response, because Composer refused two
  members that ManyForge adds to its answer.
- A motion can take its goal from a field of a stored result, such as a pick
  plan's approach pose. The goal was refused as `unknown_member`.
- History now records the scene change of a camera's observed parts
  (`replace_observed_set`). The record was refused and lost.
- **A Stop or take-over that arrives just as a motion ends no longer blocks the
  next ones.** The controller can answer the motion that just ended with an
  empty result. ManyForge took that for an unknown end and refused later blends,
  take-overs and spring-back Stops on that robot (`goal_records_unfinished`). It
  now counts as replaced by the next motion.
- A Program with a condition on a field of a model's answer starts. The start
  was refused with `not_publishable`.
- `no_feasible_candidate` now names, as its cause, why the last candidate of a
  pick or place plan failed.
- The bin picking and vision picking examples run to their end on Mock. Their
  gripper offsets, drop points and motion time limits were wrong, and the prompt
  `infer_grasp_pose_v1` (now version 2) did not ask for the pose format that
  ManyForge requires.
- **No stutter where one motion takes over from another.** The controller could
  replay a few points of the old motion slightly late when a blended or
  higher-priority motion took over. These hand-overs are now timed as Stops
  already were, so the command continues exactly.
- **The robot changes speed smoothly over a blend.** Between motions of
  different speeds it could make most of the change over the whole blend and
  the rest within its last millimetre, or take the shortest possible speed-up.
  It now takes the gentlest change that keeps the limits.
- A robot whose move ends on its own signal, or gives way to a higher-priority
  motion, now keeps showing **Running** in the Motion panel. It showed
  **Stopping** for a moment, as if someone had pressed Stop, and its speed
  slider was disabled. `motion_group_state.<group>` follows the same rule.
- Moving the speed slider no longer cancels a blend. A change that arrives while
  the blend is being handed over takes effect right after it, and one that
  arrives while a move ends on its own signal applies to the next move.
- A motion refused for its lower priority no longer cancels the blend of the
  motion that keeps running. The robot stopped between the two moves.
- A higher-priority motion that arrives in the first moments of another motion,
  for example just after a blend, now takes over as usual. It failed with
  "Running motion cannot be taken over" and the robot stopped.
- The Workbench keeps showing the live state after a Program fails on its own
  check, for example a timeout or a motion refused for its lower priority. It
  rejected that state as invalid and stopped updating.
- A move that ends on its signal, or gives way to a higher-priority motion, no
  longer shows as failed for an instant.
- Joint moves in which a joint stays still blend again. The blend was refused
  with "Prepared motion plan mismatch" and the robot stopped between the moves.
- A cell without a robot no longer reports errors about planning, the
  execution target, motion Stop, Preview and Execute.
- Stopping ManyForge no longer hangs now and then. The last records of the
  session could stay in Headless instead of reaching History, and the
  stop waited for them until Docker ended the container.
- Execute accepts every Scenario name that Save accepts. Names with a capital
  letter or a leading digit, "Untitled" included, were refused with "An
  internal check failed".
- Deployment controls no longer stay locked when an edit, such as adding a
  component, finishes while the Deployment is still being read.
- With Zenoh selected, the cell starts again: its router container starts
  directly with ROS instead of stopping at the image's build-directory check,
  and the robot controllers no longer abort at start-up, because the cell
  keeps rmw_zenoh's default timestamping.
- Regenerating the REST reference keeps the site settings schema for real
  robot addresses at `manyforge.site.v4`.
- The occupancy map integrates depth images from a camera on a moving arm
  again. An image delivered before the arm's transforms for its moment now
  waits briefly for them instead of being dropped as `pose_unavailable`.
  A tool without joint feedback, such as a pneumatic gripper without
  output, no longer stops integration with `mask_unavailable`: its moving
  links are published on TF at the position ManyForge assumes for them
  (the commanded open or closed state, or the initial one before any
  command), the same position the 3D view and collision checks use.
- A Program no longer accepts a disallowed frame or missing Scene
  resource at write time only to fail later. Setting a persistent pose
  with a valid target frame no longer fails with `frame_missing`.
- The execution host loads controllers directly, without a separate
  spawner per controller. It checks observed hardware state during
  preparation. The Fast DDS service reply profile allows up to two
  seconds for the reply reader to match, up from 100 ms. A missed
  reply can still leave the result unknown.

- A Load is no longer refused with `ros2_control_controller_load_timeout`
  because a previous controller manager of the component that ended
  abruptly still appeared ready. With Fast DDS such a manager stays visible
  for about 20 seconds; the new one now has its own name, so its requests
  never go to the old one.
- A tool with its own ros2_control lane now uses one controller per commanded
  gripper target. The controllers share one launch and switch together.
- The candidate worker now honors the same site setting for core dumps as
  the other processes.
- Updated Fast DDS to 3.6.3. Controller startup could stall when a spawner
  exited during type discovery ([#6594](https://github.com/eProsima/Fast-DDS/issues/6594)).
  This update also fixes the shutdown crash listed in earlier releases
  ([#6599](https://github.com/eProsima/Fast-DDS/issues/6599)).
- Updated ros2_controllers to 6.11.1. When a trajectory is cancelled, the
  trajectory controller now holds from the last commanded position rather
  than the measured one, which trails the command
  ([#2587](https://github.com/ros-controls/ros2_controllers/pull/2587)).
- A Load that replaces a component in a cell with an occupancy map no longer
  fails with "retained native owner differs from the planned predecessor".
  The map is rebuilt like a replaced component, so the Load is refused while
  the map is enabled. A refused Load that already stopped components names
  them (`effect: components_stopped`, `stopped_components`) instead of
  `effect: none`.
- A blend is no longer refused because of the speed override
  (`motion_replacement_scale_or_source_unqualified`). Blends of linear moves
  were always refused, and so were joint moves with tighter speed bounds.
  A speed change still in progress at the blend continues at the next
  move's speed-change rate.
- History no longer marks some Program reset or lost-record rows as "wall
  clock regressed" when no clock moved backwards. These rows are now timed
  on the Program runner's clock (`clock_owner` `program_runner:<start>`),
  like the runner's other records.

### Known issues

- **Move until signal** can, rarely, end as failed with
  `motion_interrupt_operation_retained` (`stopped_not_closed`) although the
  robot stopped correctly on its signal; the Program then ends as failed.
  Reset and run it again. Seen once, in an automated test.
- During Enable, a robot or gripper can report `component_owner_stalled`
  if an internal task exceeds four seconds (seen once on a Jetson Thor after
  about 25 minutes of running, in 0.4.1 and 0.4.2, while preparing the
  component's measured joint state). The fault clears when the task
  finishes. If it persists, restart ManyForge.
- A controller-manager reply can still be missed under load. The execution
  host now loads each component's controllers itself and the Fast DDS reply
  wait is longer, but an unanswered request is never repeated automatically:
  Load can then stop at `preparing_components` with the result unknown.
  Recover the component or Apply again to restart the failed launch.
- Universal Robots are not tested on a real robot, only on Mock and in Isaac
  Sim. In particular, a speed change made on the robot itself (its teach
  pendant slider) has never been checked against blends and Stops.
- Zenoh is not release-tested. Its router slows down with every restart of
  a ROS process in one session (for example a controller manager at a Load
  that changes a component): a Load that took about 14 seconds took about
  23 seconds after 60 such Loads, and a controller manager may wait a few
  seconds for its robot description. After roughly 700 restarts the router
  stops forwarding: Loads time out and new ROS processes hang at start-up.
  Restart ManyForge to recover. Upstream Zenoh defect
  [eclipse-zenoh/zenoh#2825](https://github.com/eclipse-zenoh/zenoh/issues/2825),
  fixed by a pending upstream change; Fast DDS (the default) and Cyclone DDS
  are not affected.

## 0.4.2 – 2026-12-05

A patch of 0.4.1 for the published ManyForge image.

### Fixed

- The GUI served by the ManyForge image (`./manyforge run`, port 9000) loads
  again; since 0.4.0 it showed an empty page. The production build split the
  third-party code into size-capped chunks that imported each other, so React
  was not yet defined when the page started. The third-party code is now one
  chunk. The development workbench (port 3000) was not affected.
- The `site_settings_unavailable` error, the real-robot guides and the
  `real_lite6_*` example descriptions name the variable for the prebuilt image,
  `MANYFORGE_SITE_SETTINGS`, besides the development workbench's
  `MANYFORGE_DEV_SITE_SETTINGS`.
- On manyforge.org, selecting a quick-start command by hand no longer copies
  its `$ ` prompt.

### Changed

- `./manyforge run` prints its start-up phases (container, Manager, Headless
  API, Program runner, Composer, Scenario) as they are reached, then the time
  to ready, the address (also from another machine) and the follow-up
  commands, instead of one long status line. `./manyforge status` still prints
  the full status.

### Known issues

- Enable can occasionally fail with `component_owner_stalled` on a robot or
  gripper (seen once on a Jetson Thor after the application had run for about
  25 minutes; also in 0.4.1): preparing the component's measured joint state
  took longer than its 4 s bound. If the fault does not clear, restart
  with `./manyforge stop` and `./manyforge run`. Still open in 0.5.0.
- Under load, a missed controller-manager reply could fail Load at
  `preparing_components`. Reduced in 0.5.0: the execution host loads the
  controllers itself and Fast DDS waits up to two seconds for the reply
  reader. A missed reply can still leave the result unknown (see the 0.5.0
  known issues).
- Program writes did not check references. Fixed in 0.5.0: a write checks
  the key's allowed frames and referenced Scene resources, and a persistent
  pose with a valid target frame is no longer refused as `frame_missing`.

## 0.4.1 – 2026-12-05

A patch of 0.4.0. Its end-to-end ROS suite, which first ran on the 0.4.0 tag,
found the defects below; they are fixed, and those process tests now run before
every release (OD-467).

### Fixed

- A status read right after a command's reply always shows that command: the
  Program engine publishes the status holding the command before it replies.
  Composer's Reset before Apply no longer fails on a slow or busy machine.
- An automatic retry waits for the Kernel's assessment of the failed motion, so
  a motion gets every retry it is configured for, whatever the timing.
- A generated tool with several jaw pairs loads and runs: one ROS node and
  transport per tool, each jaw pair with its own commands, Stop and admission.
  Enabling or disabling such a tool fences every jaw pair before waiting for
  any of them.
- A run's end is never missing from `read_run` or the cycle status: both are
  answered from the engine's current state, not from the batched status frames.
- Wait for value on an interrupt rule's state (`interrupt_state.<rule>`) works
  again: the engine sends the condition in the flat form the rules element
  accepts.
- A model node whose answer names a pose in a component frame (for example the
  robot's TCP) no longer fails with `assistant_task_failed` when the frame exists:
  the frame check reads the Manager's answer correctly.
- Retry or Replan on a node held by an operator Stop resumes only that node's
  groups; a group held by a separate Stop stays held.
- Preparing or enabling a tool with several gripper jaw pairs is all or
  nothing: when one jaw pair refuses, no jaw pair is changed, so the reported
  "not sent" is true.
- History records each acknowledged Mock simulation START with its applied and
  inactive rows (`program_node_mock_simulation`), also when the request is
  refused afterwards.
- A robot's Resume is no longer refused as `program_run_admission_pending`
  because of another robot's admission, or after the admission ended: each
  group's Resume shows only its own groups' block, and the end of an admission
  is published at once.
- Component launches no longer wait for each other: each launch has its own ROS
  home, so a component whose controller manager is slow to answer no longer
  holds up every other component's controller spawners.
- An unchanged assistant-mode read is cheap again: Headless builds the mode's
  catalog join once per change of its inputs instead of on every read, so the
  assistant's callbacks no longer take up to a second on a busy machine.
- A Stop that lands while a newly admitted motion's preparation is still queued
  retires that unprepared operation at once instead of leaving its group stuck
  in `stopping` (`selected_motion_is_stopping`).

### Changed

- A gripper command naming a jaw pair the tool does not have is refused as
  `gripper_not_configured`, also while the gripper's commands are closed.
- The `program_node_mock_simulation_end_unconfirmed` and
  `program_mock_simulation_pause_unconfirmed` History records are no longer
  specified: a lost answer on the kept connection is a component fault.

### Known issues

- Values written by Program nodes were checked only for their type: a frame outside a
  key's allowed frames, or a scene resource or target frame that does not exist, was
  not refused when written (0.3 refused it). Fixed in 0.5.0: the write is refused
  at once.
- Setting a persistent stored pose that refers to a target frame by hand (Composer or
  API) was refused as `frame_missing`. Fixed in 0.5.0.
- Concurrent component startup could leave Load at `preparing_components`
  after a missed service reply. Reduced in 0.5.0: the execution host loads
  the controllers itself and Fast DDS waits longer for the reply reader; a
  missed reply can still leave the result unknown (see the 0.5.0 known
  issues).

## 0.4.0 – 2026-12-03

ManyForge 0.4.0 replaces the Python Program runner with a C++ run engine built
on the industrial execution model. A node is one action with one result,
effects keep their place in the tree, loops are paced and the run moves on
events only. Stops, Halts and Resets follow one Stop model, which a live
matrix of 50 cells checks before each release.

Measured against 0.3.1 on the same machines (Mock lane, p50, laptop / NVIDIA
Thor / Jetson Orin):

| Step | 0.3.1 | 0.4.0 |
|------|-------|-------|
| Input edge to the next action | 461 / 481 / 498 ms | 30 / 60 / 91 ms |
| First request of a branch | 438 / 499 / 516 ms | 30 / 61 / 92 ms |
| Speed scale change | 27.5 / 60 / 103 ms | 11.5 / 12 / 14 ms |
| Motion | 116 / 265 / 310 ms | 114 / 248 / 295 ms |

Stop latency is unchanged on Thor and the Orin. On a laptop with the
powersave CPU governor it is about 3 ms slower (34 against 31 ms): the
event-driven engine leaves the CPU idle between events, so it wakes from a
deeper idle state. No work was added.

Validated on an x86 laptop, NVIDIA Thor and Jetson Orin (JetPack 7.2) in the
Mock lane; the Isaac lane and the Real lane (Lite 6 on Thor) were checked by
the maintainer.

Upgrading: Load refuses a Scenario saved with 0.3.x and offers **Upgrade and
load**: after a confirmation that lists the conversions, it converts the
Scenario folder in place (Program v5, Deployment intent v3, one name and
description, the renamed Program profile, no lane labels; see Breaking changes
and Renamed), keeps the original next to it as
`<name>.scenario.before-0.4.0-<UTC date and time>` and loads the result. Over
the API: `GET /api/scenario-documents/upgrade` lists the conversions a
Scenario needs, `POST /api/scenario-documents/upgrade` runs them. A part that
cannot be converted is named (`scenario_upgrade_conversion_failed`) and
nothing changes. For batch use the scripts remain:
`python3 scripts/convert_scenario_od46.py <Scenario folder>`, then
`python3 scripts/convert_scenarios_od369.py <Scenario folder>`; the last step,
Program v4 to v5, is done only by Upgrade and load.

### Breaking changes

- **Execution host command formats.** The execution host's commands are
  `manyforge.execution_command.v5` and its replies
  `manyforge.execution_command_response.v7` (component `fault` and `stop`
  carry `since_utc_ns`, a fault its `details`); cell admission keeps
  `manyforge.execution_command_response.v5`. An I/O watch request is
  `manyforge.io_watch_request.v4`, with `trigger`: `level` (met while the
  value holds) or `edge` (met at the first change to it after registration).
  The host serves the Program engine's requests on the engine link: motion,
  servo and pneumatic gripper (`gripper_command`, one request) and I/O
  requests, watches on inputs and rule states, rules, published values,
  planning jobs and the run scope (`open_run`, `close_run`, `cancel` by
  request id); a request it does not serve yet is refused
  `engine_request_not_available`. A request of an older version is refused
  with guidance, not converted.
- **The Program engine's process formats.** The Program runner's role
  (`program_runner`) is the C++ Program engine `manyforge_program_engine`,
  started by the Manager from beside its own executable; it addresses no HTTP
  URL (its `--headless-url`, `--snapshot-url`, `--simulation-control-config`
  and tick options are gone; `--program-socket-root` is `--manager-run-root`).
  Its liveness answers are `manyforge.program_runner_liveness.v3` (status
  `manyforge.program_runner_liveness_status.v3`): the cycle state
  `recovery_required` and the fault `program_tick_worker_failed` are gone,
  the engine's internal error is the fault `program_engine_internal_error`
  (it fences every command until ManyForge restarts), and every answer
  carries `engine_progress {counter, work_pending}`, from which the Manager
  flags an engine that has work waiting but makes no progress for 5 s
  (`program_engine_silent`: new run commands are refused, also after it
  answers again until a Reset is accepted; reads still pass; running motions
  continue; Stop always works). The Manager's run-start reads add
  `applied_program {program_revision}`, `applied_binding
  {program_binding_id}` and `retained_model_map {retained_bundle_id}` (the
  active bundle's model-map artifact with its content digest, from which the
  engine derives the Program frame facts). Its health is
  `manyforge.program_runner_health.v3`, without the three availability
  members of ports it no longer has. Its History records go to the Manager on
  the new records socket `program-records.sock`, as
  `manyforge.program_records_stream.v1` frames, each carrying one record:
  `manyforge.program_node_attempt_batch.v4` (an attempt also carries
  `caused_by`, `ended_by` and `triggers`; outcomes
  `stopped_by_earlier_failure` and `not_started`, the latter with its cause
  as its `error`), the forensic captures, and the new
  `manyforge.program_reset_outcome.v1` (one per Reset, the former
  `POST /api/execution/history/program-reset-outcomes` body). New error codes:
  `program_engine_internal_error`, `program_engine_silent`.
- **Coordinated multi-robot motion removed (OD-420).** An operation names
  exactly one participant; `coordination_policy` is gone from the operation
  request (REST, MCP, execution host), the operation state and the operation
  journal (`manyforge.operation_journal_record.v11`, journal schema 24). The
  Stop kind `partial_dispatch` is gone. The selection Stop's reply is
  `manyforge.program_execution_selection.v4`, without `widened_node_indices`.
- **Cell graph `manyforge.cell_graph.v2`.** The runtime-scale route
  qualification has no `coordinated_barrier_id` (OD-426); a v1 cell graph is
  refused.
- **Program format v5 and node catalog v4.** Programs are
  `manyforge.program.v5` and the node catalog is `manyforge.node_catalog.v4`
  with content `5.0.0`; Load refuses a v4 Program
  (`program_format_unsupported`) and offers Upgrade and load, which writes v5
  with every new setting at its default, so the Program behaves as before,
  and drops a motion group's `execution_policy: independent`; a synchronized
  group policy is refused (`program_execution_policy_unsupported`). New in the
  format, not acted on yet: a node's optional `timing` (`stop_here`,
  `blocking`, `in_flow`, `decide_ahead`, `confirm_at_blend`, each kind
  accepting the values its catalog entry lists; a value it does not accept is
  refused with `node_timing_unsupported`; omitted means the kind's default),
  the motion parameters `blend_zone_m` and `triggers` and the output key
  `stop_pose_key` of Move until signal and Probe search, and the Program
  settings `look_ahead_motions` (0 to 5, default 2) and
  `min_background_cycle_s` (1 ms to 1 s, default 10 ms). In the catalog,
  `execution.blocking` is renamed `execution.awaits_result` (not aliased),
  `execution` gains `timing {accepted, default}` and `later_motions_depend`,
  and the runner key `runners.py_trees` is `runners.program_engine`.
- **Program execution groups.** A group definition under `execution_groups`
  is an empty mapping: the `execution_policy` member and the never-supported
  synchronized policies (`common_start`, `common_start_and_finish`,
  `sync_offset_traj`) are gone (OD-426). Motion groups still select Run, Stop
  and Resume.
- **Run or Resume for several groups while some run.** A Run or Resume for
  all robots (or several groups) leaves the groups whose motion is running
  undisturbed and resumes only the held or stopped ones; when every selected
  group is already running it succeeds and changes nothing. Run or Resume of
  one running group alone is still refused.
- **Observability formats.** The session marker is
  `manyforge.workbench_session.v3` (with `application_end` and
  `manager_exit`), the session selection `…selection.v3`, and the
  previous-run report `manyforge.workbench_previous_session.v4` (adds
  `application_end`, `archived_older_marker`, `started_at_wall`,
  `reported_at_wall`); an older marker is reported with an unknown shutdown,
  its format in `archived_older_marker`, and the previous-session alarm says
  the session came from an older build and names its archive. After an upgrade the development
  workbench's `start` archives a stopped session of the older marker format
  by itself (into `previous-runs/`) and says so; one whose container may still
  run is refused with `development_workbench_session_marker_outdated`.
  History retention is `manyforge.historian_retention.v4` (three partitions, each with its own
  `record_byte_limit`). The Program-cycle journal (`program-cycle.sqlite3`) is schema 13 (was 12):
  without the acquire checkpoint, the Reset's release intent and effect claim and the reconciliation
  latch, with request keys as text; the previous-run report reports the outcome of a session
  with an older (schema 12 or earlier) journal as unknown. The control WebSocket is
  `manyforge.execution_control.v6` (v6 because its `shell.program_cycle` carries the control state
  v5 below): in `component_state` and `cell_latch` a
  component's `fault` and `stop` carry `since_utc_ns`, a fault its `details`
  (a launch fault's `output_tail`); `GET /api/components` returns the same
  rows (a plain list without a format version). History's activity records are
  `manyforge.activity_event.v2` (`program_reset_finished` requires
  `reset_stored_values`; this unreleased v2 also carries the new
  `scene_change_finished` facts, with `manager_start_id` and `sequence`).
  The Program run status is `manyforge.program_run_status.v8` (`node_running_since_utc_ns`,
  `node_wait_values`, the node status `stopping`, and the look-ahead cursor data `look_ahead` and
  `motion_marks`, empty until the look-ahead runs), inside the Program
  control state `manyforge.program_control_state.v6`, which no longer has the
  cycle state `recovery_required`; `GET /api/control/state` is
  `manyforge.execution_control_projection.v3`, without its `recovery_required`
  flag. The Program engine's status stream is
  `manyforge.program_status_stream.v2` and its command replies
  `manyforge.program_command_response.v2` (both carry the bumped control
  state or run status).
- **Launcher formats.** The Program runner no longer has an HTTP port (9011);
  Headless and the launcher reach it over local sockets, so a launch
  configuration lists two endpoints (`composer`, `headless`). The formats are
  `manyforge.operator_launch_contract.v3`,
  `manyforge.operator_launch_configuration.v2`,
  `manyforge.launch_instance_status.v3`,
  `manyforge.operator_command_result.v3` and the launch record
  `manyforge.native_operator_instance.v3`. A launch record in an earlier
  format is refused with guidance (`status_record_invalid`), not converted:
  stop that instance with the version that started it, then use a new
  instance. *Integrators:* accept the new ids from `--json`.
- **A Scenario has one name and one description.** A Scenario is named by its
  folder (`<name>.scenario`) and described in its `scenario.yaml`. The Program
  no longer has a `program_id`, `name` or `description`, and the Deployment no
  longer has a `deployment_artifact_id`, `name` or `description`; the Program
  settings no longer edit a name or description. What is applied is identified
  by the Scenario and the content revisions (`deployment_revision`,
  `program_revision`, retained bundle, graph revision): `program_id` and
  `deployment_artifact_id` are gone from the Apply, run, operation and status
  payloads too. Loading a Scenario that still has these fields is refused
  (`scenario_document_dropped_fields`); Upgrade and load, or
  `python3 scripts/convert_scenarios_od369.py <Scenario folder>`, removes them
  and updates `scenario.yaml`. The separate Program and Deployment saves
  (`POST /api/program/save`, `/api/program/save-as`, `/api/deployment/save`,
  `/api/deployment/save-as`, their assistant tool actions and the
  `MANYFORGE_PROGRAM_WRITE_ROOTS`/`MANYFORGE_DEPLOYMENT_WRITE_ROOTS` settings)
  are removed: Save and Save as save the whole Scenario, and the assistant
  saves with `manyforge_scenario` `save`. A Manager Apply journal of an
  earlier version is refused; start with a fresh journal.
- **Collision rules replace clearance settings, contact policies and support
  contacts.** How close two parts may come, and which may touch, is now set in
  one place: a list of collision rules, each holding the pairs of its two
  selections with one value, `clearance_m`, `contact` (optional
  `max_penetration_m`; `end_from_fraction`, 0.8 when left out, 0 for the
  whole move) or `release`. Cell rules
  are in the Deployment (`collision_rules`, the **Collision rules** section of
  the Deployment editor); move rules are the `collision_rules` parameter of
  the five motion nodes and, with a leg per rule, of Plan pick sequence and
  Plan place sequence. Removed: the robots' `collision_clearance_m` (now the
  Deployment's first rule, still 1 mm by default and still for robot against
  Scene object pairs only), the motion nodes' `clearance_m`,
  `contact_policy_id` and `contact_scene_resource_id`, the Program's
  `contact_policies` (`manyforge.contact_policy.v1`) with their editor and
  assistant tools, and Scene objects' `support_contacts` with their card. The
  attach node's `touch_bodies`, SRDF disabled pairs and attachment
  `collision_exclusions` are unchanged. No node requires a rule any more:
  Plan pick sequence and Probe search take a contact rule only when the
  Scenario wants the contact. A pick allows no contact by itself: without a
  contact rule on the descend leg the gripper may not touch the object.
  - **Holder contacts are per move.** A carried object's contact with its
    support was allowed for every move while it was carried; it is now a
    `release` rule on the lift and a `contact` rule on the last place move,
    and the moves in between keep the normal clearance to the support.
  - **One depth code.** `contact_penetration_exceeded` (rule, pair, depth,
    limit) replaces `grasp_contact_penetration_exceeded` and
    `contact_penetration_exceeds_policy`, and `contact_rule_violation`
    replaces `contact_policy_violation`. A clearance refusal names its rule
    (`collision_rule_id`). The execution history filters by
    `rule_id` instead of `contact_policy_id`; its file is now
    `history.v10.sqlite3`, and an earlier History file stays on disk unopened.
  - **TCP contact bodies.** A descriptor's `tcps` row and a custom TCP can
    list `contact_bodies`. Without the key a gripper's TCP takes its pads,
    else its fingers, and a passive tool's TCP none.
  - **Grip body.** A gripper descriptor's `gripper.touch_links` and the
    Deployment gripper row's `touch_links` are replaced by one collision body
    named in the descriptor, `gripper.grip_body`.
  - **File formats.** Program `manyforge.program.v4`, Deployment
    `manyforge.deployment_intent.v3`, Program Binding
    `manyforge.program_binding.v4`, node catalog content 4.0.0. Older files
    are refused. Load offers **Upgrade and load** (see Upgrading); for a
    single Program file or batch use,
    `python3 scripts/convert_scenario_od46.py path/to/my.scenario`. The script
    rewrites `program.yaml` and `deployment.yaml` together, prints what it
    changed, and names what it cannot convert. The bundled examples are
    converted.
  - **Picking links and model groups.** A cell rule can select an SRDF group
    of a component's model (`model_group`). The rule table lists the cell
    model's links and planning groups of the chosen component instead of
    taking typed names.
  - **Preview and confirm.** The Deployment Preview lists the collision rules
    an Apply adds, removes or changes, with the members of both selections
    before and after. Confirming the Preview confirms them; an Apply request
    without the rule ids (`confirmed_collision_rule_ids`) ends with
    `collision_rule_confirmation_required`. Two cell rules that hold the same
    pair are refused by the Preview and the Apply (`collision_rules_overlap`).

  See [Collision rules](docs/authoring/COLLISION_RULES.md) and
  [TCPs](docs/authoring/TCPS.md#contact-bodies).

- **Fixed and static bodies form one collision class.** The effective
  collision policy lists `static_body_ids` (sorted, unique) instead of
  `allowed_static_static_pairs`: two static bodies (cell-fixed Scene object
  shapes and static component bodies) are never checked against each other,
  with the same meaning as before. The policy format is
  `manyforge.collision_policy.v3`, and a `SetCollisionPolicy` request carries
  `static_body_ids`. A large cell no longer builds a pair list that grows
  with the square of its fixed objects.
- **The scene store is in memory only.** `logical-scene.sqlite3` and the
  Manager option `--logical-scene-database` are gone; the previous-session
  report has no scene family (see Observability formats; a pending v2 report
  is still accepted). A scene larger than the status stream can publish is
  refused at commit with `scene_too_large`.
- **Stale Resume and Execute refusals carry their own code.** A Run or Resume
  prepared before the Program hold changed is refused
  `program_selection_revision_stale`, and an Execute after a Halt
  `program_halt_release_stale` (both HTTP 409), instead of
  `invalid_state_transition`; the reason in the details is unchanged.
- **Removed error codes:** `kinematic_receiver_time_skew_exceeded` (see
  Changed), `native_projection_effective_policy_mismatch`,
  `manager_scene_runtime_transport_invalid`, the separate-save codes
  `program_saved_baseline_not_adopted` and
  `deployment_saved_baseline_not_adopted`, and the contact-policy,
  support-contact and contact-grasp codes replaced by the collision rules
  (for example `invalid_contact_policy`, `unknown_contact_policy_id`,
  `penetration_exceeds_policy`, `support_contact_reference_exists`,
  `motion_clearance_invalid`), `program_runtime_retry_count_exhausted` (the
  engine's retry counts never reach the bound it guarded) and
  `program_run_context_unavailable` (a motion preview without the run is
  refused `program_run_not_found`). Renamed codes are listed under Renamed.
- **Removed Headless routes:** `GET /api/scene/runtime-owner`,
  `POST /api/scene/runtime-latch` and `POST /api/scene/transactions/status`;
  the Program runner reads and latches the scene at the Manager directly.
  The Manager commands are `manyforge.manager_command.v5`
  (`scene_owner_read` takes optional `scene_resource_ids`, the rows to read;
  a scene transaction's `request_context` may name the HTTP request and its
  transport for History; the result lookup `scene_transaction_status` is
  removed, so a lost scene-commit reply is an unknown outcome and the Program
  node fails without sending it again; the run-start reads `applied_selection`,
  `applied_status`, `committed_activation`, `manager_graph`, `manager_status`,
  `cell_latch`, `node_environment` and `run_readiness` are added, answered as
  `{read, value}`); an earlier command is refused. The replies stay
  `manyforge.manager_command_response.v3`.
- **Composer `/health` drops `restorationGates`.** The `restorationGates` /
  `restoration_gates` field is removed from Composer `/health`, its 503 reply
  and the node-environment data (it carried only placeholder values). The
  node-environment projection is `manyforge.node_environment_projection.v4`
  and the Program runner's node availability
  `manyforge.node_execution_availability.v2`.
- **Save writes only what is applied** (Save Scenario, Save Scenario as, and
  the Program and Deployment Save into the open Scenario), so every saved
  Scenario loads again. With Draft edits that are not applied, Save asks once
  and writes the applied state; the Drafts keep the edits. Over the API the
  request needs `confirmUnappliedExcluded: true`, else it is refused with
  `scenario_save_unapplied_edits`. Such a save records the Scenario as
  `ready`.
- **Scenario lane labels removed** (file format change). The Program's
  `compatibility.lanes` and the Deployment's `compatibility.lane` are gone,
  with the **Supported lanes** checkboxes in Program settings; a Program or
  Deployment that still names them is refused (Load of a saved Scenario with
  `scenario_document_dropped_fields`). Upgrade and load, or
  `scripts/convert_scenarios_od369.py`, removes them. Each
  component's own lane is the only lane, and one Scenario may mix lanes.
  Component-catalog entries from example Scenarios now carry their row's own
  lane.
- **Model sources and scene meshes only from allowed folders.** A Deployment
  model source (`urdf`, `srdf`, `package_roots`) or a Program scene mesh
  outside the allowed folders (the checkout, `examples/`, the site
  `project_folders`) is now refused, naming the path and the allowed folders;
  the Manager option `--scene-asset-root` is removed. See "Scene meshes from
  any project folder" under Changed.
- **Machines are now robot controllers (OD-462)** (file format change). The
  component kind `machine` is `robot_controller`, and its descriptors are in
  `components/robot_controller/`. The profile ids `ufactory.lite6_machine` and
  `ufactory.uf850_machine` are `ufactory.lite6_controller` and
  `ufactory.uf850_controller`. A new one is created with
  `scripts/manyforge component new robot_controller <vendor>.<name>`. Owners
  and members work as before: the robot controller holds the connection, the
  driver process, the controller errors and power; the arm and the I/O banks
  are its members, run on its lane, go offline with it, and Recover is on the
  robot controller. A Scenario saved with 0.3.x is converted by Upgrade and
  load: the old ids become the new ones, and a UR arm without its robot
  controller gets the robot controller and I/O rows (see "UR arms have a
  robot controller" under Changed). **Not converted:** a Scenario saved with
  a 0.4.0 development build before this change (Deployment intent v3 with the
  old ids). Load refuses it, and Upgrade and load does not offer to convert
  it. Editing the ids by hand is not enough, because the Scenario's
  `scenario.yaml` records the content digest of each file. Build it again: a
  Scenario made by a script, by running the script again; otherwise with New,
  adding the robots again under **Robots**, and copying the Program over. *Integrators:* the Composer component
  catalog (`GET /api/deployment/component-catalog`) lists these entries with
  kind `robot_controller` instead of `machine`; use the new kind and ids in
  descriptors and Deployments. The error code
  `deployment_machine_part_without_machine` is now
  `deployment_robot_controller_part_without_robot_controller`.

### Added

- **The model receiver, a new application process (role `model`).** The
  Program's AI model steps (Query model, Build and Validate scene selection)
  run in their own Python process, `python -m manyforge_model_receiver`,
  which the Manager starts after the cell's first baseline, as it starts
  Composer. It serves the Program engine on `model-receiver.sock` (L3, in the
  Manager run root) through the C++ engine link (binding
  `manyforge_headless_py.ModelReceiverLink`), reads the scene from the
  Manager, takes the snapshot image from Composer, and commits each model
  attempt's audit record to the Manager's History before it answers. Every
  request carries its captured contract, so the process keeps no state
  between requests. The steps behave as before: parse retry, confidence
  gate, the authored failure policy, the snapshot image, the audit and the
  author's `timeout_s`. The engine connects to it at the first Run whose
  Program has an AI model step; if it cannot, that Run is refused
  `model_receiver_unavailable`. New codes: `model_receiver_unavailable`,
  `model_receiver_socket_unavailable`, `model_receiver_request_invalid`,
  `model_receiver_request_oversized`, `model_receiver_response_invalid`,
  `model_receiver_response_oversized`.
- **The engine link, new format `manyforge.engine_link.v1`.** The execution
  host listens on `execution-engine.sock` and the Manager on
  `manager-engine.sock` (each in its run root) for one kept, ordered
  connection from the Program engine: canonical JSON frames with request ids
  and receiver sequence numbers, a hello that names the role and the
  application start, and the continuation packets of the Program sockets.
  A closed link is a component fault, with the new codes
  `execution_owner_connection_lost`, `manager_connection_lost` and
  `model_receiver_connection_lost`; nothing is re-sent. The Manager serves
  the scene element on it (scene commits and the scene reads, in arrival
  order) and pushes the scene revision fact `scene_revision` on every scene
  change, before the result of the engine's own commit. The one-shot
  sockets are unchanged, except
  that a Manager client that connects and sends nothing no longer holds up
  other clients.
- **Observability.**
  - A crash of the Manager, the execution host or a candidate worker prints
    the fatal signal and a backtrace before the process ends as before;
    Python processes print every thread's traceback (`faulthandler`). Core
    files are off by default; the site setting `core_dumps: {enabled,
    max_bytes}` (`manyforge.site.v2`) allows them up to `max_bytes` each,
    where and how long they are kept is the host's `kernel.core_pattern`.
  - One JSON line format for the Manager, the execution host, Headless, the
    Program runner and Composer (UTC `timestamp`, `level`, `process`, `pid`);
    Headless and the runner take `--log-level` (default INFO).
  - The Manager records how the application ended
    (`application-end.json`: a process exit with its exit status or signal and
    core dumped, a stop request, or a Manager failure, and the time); the
    previous-run report and its alarm name them.
  - History records operator commands and refusals (`command_finished`),
    manual output writes (`io_output_written`), Program run start, end and
    audit events, lost records (`historian_records_lost`), one clock anchor per
    start, and captured motion traces (`motion_trace_captured`: a failed
    operation or an escalated Stop writes the trace automatically). Records
    name their caller (`request_id`, transport `http`/`ws`/`mcp`). Program
    node attempts have their own retention budget.
  - Refusals, the ones the Program runner receives included, carry their
    typed code and details (for example the age and limit of an expired
    control); a launch fault carries the process's last output lines; a fault
    and a component stop carry `since_utc_ns`.
  - A start that finds the previous container removed without its console
    output says so (`previous container <id> was removed without console
    evidence`) and continues; a start whose container exits or is not ready
    prints its last 200 console lines with Docker's times.
  - `python -m manyforge_headless_api history export` and
    `./manyforge collect [--list]`; evidence captures have timestamps and are
    kept to the newest 10.
  - Composer: History shows local time with milliseconds (the date on each
    row, the full UTC time in the tooltip); times are stored and exported in
    UTC. Also the recorded event with Copy, Set filter, Follow and a run
    timeline; recent notices; waiting conditions (see below). A fault's start,
    a failure capture and a recent notice show local time the same way.
- **Springs.** A contact rule with `max_compression_step_m` is a spring: the
  pair may press in up to `max_penetration_m` (the stroke), and the overlap
  may grow by at most the step limit between samples, checked at most 1 mm of
  tool travel apart (`contact_compression_step_exceeded`); it may shrink
  freely. A Tool's `spring_slider` declares its stroke, trip depth, optional
  release depth and step limit, and with `swept_space: true` adds a
  collision body over everything the slider reaches. The slider is a frame of
  the tool: an object attached to it is carried by the slider. A move rule
  that names the slider (`spring_slider`, with `b`) takes its numbers from
  the slider and treats the slider and its carried objects as one spring,
  compressed by their deepest overlap. An `attached_object` selection may
  name the carrying body (`collision_body_role_id`). The viewer draws a
  pressed part shifted back by its live compression, a slider together with
  its carried objects (display only). See [Collision rules](docs/authoring/COLLISION_RULES.md#springs).
- **Mock inputs from geometry.** An I/O member row's `mock_inputs` makes an
  input follow the cell on Mock and Isaac, for example a holder sensor that is
  true while a carried tube is pressed into a part deeper than a trip depth;
  on Real the physical input is read, so a Program uses one signal on every
  lane. A row may name a Tool's spring slider instead (`spring_slider`, with
  `b`): the input then follows the slider's trip and release depths, for the
  slider and the objects it carries. See [Mock inputs from geometry](docs/authoring/ADDING_A_COMPONENT.md#mock-inputs-from-geometry).
- **Depth between two meshes.** Where a depth is checked (a contact rule's
  `max_penetration_m` and `max_compression_step_m`, a Mock input's
  `trip_depth_m`) and both parts are triangle meshes, the depth is how far one
  mesh is inside the other, measured from its vertices; it used to be the
  overlap of the deepest two triangles and read far too low. Both meshes must
  be closed surfaces (`mesh_not_closed`, listed in the Deployment Preview);
  the precision follows the triangulation. See [Depth between two meshes](docs/authoring/COLLISION_RULES.md#depth-between-two-meshes).
- **Robots see each other.** Planning, pre-dispatch validation, the runtime
  monitor and the look-ahead use the other robots' measured positions, every
  gripper's fingers and every carried object; a stale or missing peer follows
  the stream-stale rule.
- **Waiting conditions are shown.** While a Program waits for a key value, an
  input or a gripper state, the viewer's Activity row lists each condition,
  its current value, how long it has waited and the nodes waiting on it. An
  open operator question shows as a warning with one button per answer.
- **A Scenario's default 3D view.** Viewer settings → Default view saves the
  camera; Load and Reset camera go to it.
- **Program reference status on the Program tab:** a dot, green when every
  reference resolves, red with the count of issues, grey when unknown; it
  opens the list.
- **Tools made from parameters.** The Tool model (`manyforge.tool`) makes a
  tool without a controller of its own from its parameters: a body, chains of
  fixed elements leading to its tool ends (jaw pairs, spring sliders, probe
  tips) and its TCPs, each belonging to a tool end or the body. The
  parameters live inline in the Deployment row (or in a parameter file it
  names) and are edited on the tool's component page (Body, Chains, TCPs,
  Wiring, Mass) with a 3D preview and Export. Each jaw pair is a gripper
  target; the Deployment holds only its wiring (valve outputs, optional
  sensors). An Apply that leaves the tool unchanged keeps it running.
  Mesh paths follow the project path rule, as Scene meshes do: relative to
  the Scenario folder (or to the parameter file's folder) or absolute, `..`
  allowed, inside an allowed folder; a mesh picker writes them. Load keeps
  the meshes' content with the model and writes nothing into the project.
  Export names the meshes where they are, or copies them into the export
  folder.
  [Adding a component](docs/authoring/ADDING_A_COMPONENT.md#a-tool-from-its-parameters).
- **Current key values in the Keys panel.** The viewer's **Keys** panel
  lists every declared key of the run with its type and current value
  (poses compact), re-read while the panel is open whenever the run's state
  or a node's status changes; *No run is active* without a run. A value
  beyond the diagnostic bounds shows *too large to show*. New read-only
  `GET /api/program/runs/{program_run_id}/blackboard-values?application_start_id=<id>`
  (`manyforge.program_runtime_blackboard_values.v1`), on Headless and
  Composer. See [Blackboard keys](docs/authoring/BLACKBOARD_KEYS.md).
- **A project's own passive tool.** One generic passive tool,
  `manyforge.passive_tool`: a mount frame and a TCP frame only, no joints,
  groups, gripper or controller, so it names no lane and runs on every lane
  (Mock, Isaac, Real) on the host's generic adapter. A project supplies its
  own URDF (no SRDF needed), meshes and TCP through the component's
  `model_source`: its tool folder is the package `passive_tool` (mesh URIs
  `package://passive_tool/...`),
  and the tool's mass and centre of mass come from the URDF's `<inertial>`
  elements (none is 0 kg) into the robot's payload, on Real the controller's
  TCP payload. It mounts on a robot's `flange` like every tool. Add component
  offers it with a neutral placeholder model; the Components page shows its
  lane as "Every lane". A tool descriptor without a `gripper` section is
  passive and declares `lanes: {}`; a model folder named after its
  `model.package_name` is its own package. See
  [Adding a component](docs/authoring/ADDING_A_COMPONENT.md#a-projects-own-passive-tool).
- **Motion group state keys.** Every motion group of a Program (each
  execution group a node names, and `all`) has a read-only system key
  `motion_group_state.<group>` holding the group's state as the Motion panel
  shows it: `ready` (waiting for Run), `running`, `stopping`, `held`
  (stopped), `mixed`, `faulted` or `unavailable` (no current Run). Program
  logic can now test whether a robot is stopped. `motion_group_state` is a
  reserved name, like `node_outcome` and `interrupt_state`. A Halt now shows
  every group in the Motion panel and the key as Stopping, then Stopped
  (before, the groups showed no state while halted). See
  [Blackboard keys](docs/authoring/BLACKBOARD_KEYS.md#motion-group-state).
- **Linear pose moves.** Move to pose, Move until signal and Probe search take
  `motion_type: joint | linear` (default `joint`, existing Programs unchanged).
  `linear` moves the tool on the strict straight line from the move's start
  pose to the goal, planned as a Cartesian path with no joint-space fallback,
  with Follow Cartesian path's step, timing and angular settings; interrupt
  rules work in both modes. A linear move joins a still-moving robot when its
  connector is proven within the joint limits and the move's tolerances of the
  line, and otherwise the robot stops first. A Follow Cartesian path that
  would take over a still-moving robot is refused at once
  (`cartesian_path_moving_takeover_refused`) and the running move continues;
  before, it was attempted and always failed. See
  [RoboPlan adapter notes](docs/reference/ROBOPLAN_ADAPTER_NOTES.md#cartesian-paths).
- **I/O banks: a PLC as an I/O device.** A device with up to 64 digital
  inputs and 64 outputs per bank, such as a PLC, is an owner-less model-form
  I/O device on the new `ros_io_bank` adapter family: state and command on
  `/<component_id>/io_bank/state` and `/command` (new package
  `manyforge_io_interfaces`, 200 Hz by default). One command in flight per
  bank: writes that arrive meanwhile go out merged in the next command
  (`uint8[64]` OFF/ON/KEEP, one write per output, order kept). The device
  decides it in its state (`applied_seq`, `applied_result`, `device_code`,
  `refused[64]`): each caller gets its own outcome, a refused output
  `io_output_source_rejected`; no decision within 40 device cycles, a stale
  stream or a device restart is `io_output_acceptance_unknown` for every
  write in the command; outputs read back with
  `manyforge_write` and `outside` sources, as the xArm's. A shipped generic
  model `manyforge.io_bank_64x64` (`I0`-`I63`, `Q0`-`Q63`) is offered by Add
  component; Mock and Isaac lanes use the host's Mock I/O. `sim_plc` gains a
  bank mode (`mode: bank`) with test switches. The xArm's I/O read-back now
  runs on the same shared bank tracker, unchanged. See
  [I/O banks](docs/authoring/IO_BANKS.md), with a ROXSIE example.
- **A prebuilt ManyForge image.** GitHub builds the complete application
  (native programs, Python modules, the built GUI) for amd64 and arm64 on the
  release's ROS image and publishes it as
  `ghcr.io/pastoriomarco/manyforge:<VERSION>`. A user needs only Docker,
  Python 3, the image and their Scenario folders: copy the launcher kit out
  of the image and `./manyforge run [--project <folder>]` starts it with
  nothing to compile and Composer serving the GUI at port 9000;
  `./manyforge status`, `logs` and `stop` inspect and stop it. Its programs
  ship without debug information (about 0.15 GB on top of the ROS image
  instead of 2.4 GB); a source checkout of the same version builds them with
  it (TROUBLESHOOTING, "Debug information for a crash"). `./manyforge`
  reads product variable names (`MANYFORGE_SITE_SETTINGS`,
  `MANYFORGE_DATA_DIR`, `MANYFORGE_RUNTIME_STATE_ROOT`,
  `MANYFORGE_CONTAINER_NAME`, `MANYFORGE_START_TIMEOUT_SECONDS`); it runs as
  the container `manyforge` with its data under `.manyforge/` in the launcher
  folder, and it and the development workbench refuse to run at the same
  time, whatever their container names. Developing
  keeps the ROS image with the source checkout (`pull`, then `start`). The
  image records its source commit and ROS image digest, with build
  provenance; the licence files of the frontend's npm packages are in it,
  described in `THIRD_PARTY_NOTICES_MANYFORGE_IMAGE.md`.
- **Release images publish themselves.** Pushing a `vX.Y.Z` tag runs the ROS
  image workflow (which only adds the version tag when its inputs are
  unchanged); its success builds and publishes the ManyForge image of that
  tagged commit. Both refuse a tag other than `v<VERSION>` on the commit built.
- **`./scripts/compose-dev.sh logs`** shows the workbench container's log,
  passing its options to `docker logs`.
- **Ask operator node** (`operator.request_choice`, category Recovery): asks
  the operator a question (`message`, `severity`) with 2 to 8 answers, each
  with the node result it gives; the chosen `option_id` can go to an
  `output_key`. Only its branch waits; the tree keeps running, and several
  questions can be open at once. `hold_motion` stops the named motion groups
  (or all) at node start like the operator's Stop; they stay stopped until
  Run. The question shows in the Program run panel with the recovery offers
  and is answered there or through `POST /api/cycle/recovery-actions`; it has
  no time limit and is recorded in History. A failure answer fails the node
  with `operator_choice_failed`. See
  [Interrupts](docs/authoring/INTERRUPTS.md#asking-the-operator-from-the-program).
- **Stop motion groups node** (`motion.stop_groups`, category Recovery): stops
  the listed motion groups (or all) like the operator's Stop and succeeds once
  the Stop completed; the groups stay stopped until Run. A Stop that ends
  uncontained fails it with `motion_group_stop_failed`.
- **Tools without a robot.** Add component → Tool offers **Not mounted yet**
  under **Mount on** (also when no robot has a free flange): the tool row is
  added without an attachment row and without a root pose, and is mounted
  later, or unmounted again, with **Mounted on** on its page. Only a tool may
  be unmounted. Preview and Apply refuse while a tool is unmounted
  (`deployment_tool_unmounted`, naming the tool). See
  [Unmounted tools and Replace tool](docs/authoring/ADDING_A_COMPONENT.md#unmounted-tools-and-replace-tool).
- **Replace tool.** **Replace with…** on a mounted tool's page swaps it for
  another tool of the Draft in one Draft edit: the new tool takes over the
  mount, every reference to the old tool in the Deployment and Program Drafts
  names the new one, and the old tool leaves. The page then lists the command
  targets, frames and collision bodies those references name that the new
  tool does not declare, to fix before Apply
  (`POST /api/deployment/draft/components/replace-tool`).
- **Node attempts and scene changes in History.** History records one
  `program_node_attempt_finished` event per finished Program node attempt
  (node instance, node type, run, attempt, start time, duration, result with
  its typed error, and for a scene node the scene operation and object), and
  one `scene_change_finished` event per scene change made outside a Program
  node, whoever made it (Composer, the assistant, MCP, any HTTP caller, the
  Program runner's own scene preparation and clears, the execution host):
  the operation, object, caller, the Manager's commit time, result and
  committed scene revision. Headless records them from the Manager's status
  stream (`manyforge.manager_status_stream.v2`, new `scene_changes`
  section); changes it could not read in time are one lost-records event.
  A run's node timeline and its scene changes can be read afterwards. Node
  attempt events have their own History retention budget (see Observability
  formats). See
  [History](docs/operations/OBSERVABILITY.md).

### Changed

- **Every arm is under Robots in Add component (OD-462).** The Machine kind
  is gone. Adding a Lite 6, UF850 or UR adds the arm with its robot
  controller and I/O. The Components page shows the owner as the arm's robot
  controller ("<id> · robot controller"), with its **Arm and I/O**. **Remove
  robot from Draft** removes the robot controller, the arm and its I/O; the
  arm or an I/O bank alone can only be deactivated. The word "machine" is no
  longer used for it in Composer and the documentation.

- **UR arms have a robot controller (OD-462).** The UR10e and UR5e are robot
  controllers like the UFACTORY arms: `universal_robots.ur10e_controller` and
  `universal_robots.ur5e_controller`, with the members arm, control-box I/O
  (`..._controller_io`) and tool I/O (`..._tool_io`), on Mock and Isaac. The
  UR examples are converted; their arm keeps its component id.

- **A released Program failure hold acknowledges its alarm (OD-457).** When
  Retry, Continue, a recovery action, a manual result or Reset releases a hold,
  the same command acknowledges its `manyforge.program.operation_failure`
  activation, and History records that command's caller. The Program cycle
  status gains `failure_releases`, the holds operator commands released, newest
  first, at most 8. The Program-failure observation is
  `manyforge.program_failure_condition.v3`, with `resolved_by`.

- **Node statuses after a Stop (OD-458).** Every node of a run, the root and
  control nodes included, shows its own status. When a loop or retry runs its
  body again, the nodes inside show idle until they run in that pass. After a
  Program Stop, nodes that had finished keep their result instead of showing
  idle.

- **Program runs go through the Manager.** Run start, Resume and every other
  Program command and read reach the Program runner through the Manager
  (`manager-run.sock`), and the Program status through
  `manager-run-status.sock`; the Manager is their only client of the runner's
  sockets. Before it relays a run start the Manager checks the applied
  Program and the runner's node availability, as Headless did: the refusal
  codes are unchanged and name the producer `manager`. Stop still goes
  straight from Headless to the execution host. The REST, WebSocket and MCP
  interfaces are unchanged. The Manager takes `--artifact-root`,
  `--node-catalog-path` and `--node-environment-manifest-path` (both
  launchers pass them). Headless's applied-Program, committed-activation,
  Manager status and graph and run-readiness reads are the Manager's own
  (same shapes). A Manager reply larger than one packet is sent as
  continuation packets, up to 16 MiB.
- **History is kept by the Manager.** The Manager owns the History store
  (`--historian-directory`; the file stays `history/history.v<N>.sqlite3`)
  and serves it on `manager-history.sock`: Headless's records, History
  queries, History health and the disk signals of the disk check go there,
  and the Program engine's records reach it from its records socket. The
  History routes are unchanged; a large History reply comes from the Manager
  in pages and is answered whole, as before. History records are
  `manyforge.activity_event.v4`: a Program node attempt also carries
  `caused_by`, `ended_by` and `triggers` (v3), and its outcome may be
  `stopped_by_earlier_failure` (v3) or `not_started`, with its cause as its
  `error` (v4). Events already stored keep the version they were recorded
  with and read as before.
- **Execution event stream v5 (`manyforge.execution_event_stream.v5`).** Each
  resident operation in `state.operations.resident` also carries
  `recovery_assessment`: null before the operation's recovery assessment was
  first published, else `{assessment_revision, status, reason_code}`. When a
  participant's assessment changes (for example when a Stop's cleanup ends)
  the stream pushes the new one, so a Resume that waits for the Stop to settle
  continues without reading it. A reader of v4 refuses the v5 frames.
- **Busy refusals answer HTTP 503.** Headless answers a refusal whose code
  ends in `_busy` (for example `execution_submission_lane_busy`) with 503,
  "try again", instead of 500, and so does `apply_in_progress`; the two busy
  codes that mean a conflict with another operation stay 409.
- **Program steps are faster.** The Program runner no longer calls Headless
  over HTTP: a C++ core in the runner (Headless uses the same one) sends each
  effect over local sockets, scene reads, commits and the between-node latch
  to the Manager, motion, gripper, I/O, value and rule requests to the
  execution host. These calls no longer run on the Program tick, and an
  owner's answer, or a change of an operation or planning job the run waits
  for, wakes the run at once instead of at its next 10 ms tick. A Scene node
  reads only its own object from the Manager, and a run's first frame-pose
  read uses the run's sealed sources instead of reading the Program files
  again. A scene change itself does less work: the
  static-body class rule above, one validation and one digest per commit,
  fewer Manager-to-host calls (the scene owner no longer holds its lock across
  them; a concurrent change is refused as `stale_revision`), pose-only updates
  without a policy projection, and a publication wait that reads only the
  committed revision; GUI and API scene reads skip a second refresh whose
  result was discarded. Results are unchanged: a refusal reaches the node with
  its typed code and details, a value write returns the execution host's
  result, and Resume, replanning, Retry and Continue after a Stop of one robot
  work as before. The Program's own Stop nodes never wait behind the run's
  other requests: they are sent at once and withdraw the motion and gripper
  starts the run queued before them.
- **Reset stored values is its own Reset option.** **Reload initial scene**
  now reloads only the Scene and keeps stored values. The new option
  **Reset stored values to their initial values** (off by default,
  independent of the other options) returns every persistent key to
  `initial:`; its confirmation lists the values it resets, and the resets are
  recorded in the stored-value edits as before. *Integrators:* the Reset
  request (`POST /api/program/cycle/reset`, control command `program_reset`)
  takes `reset_stored_values` (default `false`), and the cycle status's
  `reset_options` and History's `program_reset_finished` record carry it. A
  client that relied on Reload initial scene to reset stored values sends
  `reset_stored_values: true`.
- **A component fault stops every robot in motion.** When any component
  (robot, tool or I/O device) enters a fault while motion runs, every moving
  robot stops with its fault Stop profile, as for a runtime collision, in
  addition to the cell latch. The Stop has kind `component_fault`; the
  stopped move ends with the error `component_fault` naming the component,
  and its node fails or holds for the operator per its recovery policy.
  Before, the fault only latched the cell. An e-stop, an offline component
  and a simulation that is not playing are unchanged.
- **A runtime-collision Stop can be retried.** A move whose collision Stop
  was contained cleanly ends Stopped, with Retry (a new plan from where the
  robot stopped) and Continue; automatic retries follow the node's recovery
  policy. Robots added in the Composer get the fault Stop profile
  `soft_on_path`.
- **Readings of several robots are not refused for arriving apart.** A goal
  in the frame of an object another robot holds no longer fails when the two
  robots' states were received more than 10 ms apart (a busy machine);
  each source's own freshness check stays.
- **A command's age is measured when it arrives.** The 750 ms freshness of a
  control command now ends when the backend receives it, so a busy backend
  no longer refuses it as outdated; the message says to send it again.
- **Program Reset retires a motion preparation that failed before it
  started**, and Apply checks that the kept components' kernels are idle
  before any effect (`apply_requires_idle_kept_component`).
- **Attach accepts the frames and bodies of a tool mounted on the arm** (for
  example a spring slider), with the arm as the target.
- **The top bar shows the Scenario's name**, with the shown document and
  folder in its tooltip.
- **Keys panel:** a stored key offers Edit value, Edit initial (opens its
  declaration) and Reset to initial. The panels over the 3D viewer are
  semi-transparent.
- **Collision geometry comes from the model.** A model-bearing component's
  collision links that no named body covers form its `default_collision` body;
  an unbound default contributes nothing.
- **The runtime blackboard editor moved to the viewer's Keys panel** (with the
  stored values); Program run details keep the audit.
- **Scene meshes from any project folder reach collision checks and the
  planner.** Apply (Load, Program Apply, Revert) stores a copy of every Program
  scene mesh in the activation, named by its content, as it does for model
  sources; the Program keeps its paths. The collision checks and the planner
  read only that copy, so a mesh in a mounted project folder works like one in
  `examples/`, and absolute and relative paths behave the same. An object added
  later by a Scene call has its mesh stored when it is added. One path rule,
  in the viewer, Load, Apply and Export, for scene meshes and for Deployment
  model sources (`urdf`, `srdf`, `package_roots`): relative to the Scenario
  project folder, or absolute, inside an allowed folder (the checkout,
  `examples/`, the site `project_folders`; anything outside is refused, see
  Breaking changes); no URI scheme in a mesh path, no current-directory
  fallback. The planner worker keeps running across projections whose scene
  content is unchanged. A re-Apply uses the current file content
  (`scene_mesh_content_changed` is gone). The bundled examples' mesh paths are
  now project-relative. Formats: activation preparation request v5, prepared
  activation v8, planner worker protocol 17. See
  [Paths inside a project](docs/operations/DEVELOPMENT_WORKBENCH.md#paths-inside-a-project).
- **Component descriptors are `manyforge.component_package.v2`** (file
  format change). Version 2 adds an optional `index` per signal of a
  model-form I/O device and leaves its `lanes.real` keys other than
  `adapter` and `input_maximum_age_ms` to its adapter family, which checks
  them at Apply (the xArm family its `bank`). A `v1` descriptor is still
  read as before; new and shipped descriptors are `v2`.
- **Install options renumbered**: 1 runs the prebuilt image, 2 pulls the ROS
  image and builds from the checkout, 3 builds the ROS image from source, 4 is
  the operator launcher.
- **A named built frontend runs without Vite.** `dev-workbench.py serve
  --composer-static-dir` now serves only that build from Composer, as operator
  mode does.
- **`start --project` also accepts a project in a project folder**, by its
  absolute host path, besides `examples/`.
- **`node_outcome.<node>` is `none` again at each new attempt** of the node
  (tree entry, operator Retry, a hold release, automatic retry); it still
  changes to the outcome when the node ends. Before, it kept the previous
  outcome until the node ended again.
- **A node whose start a Stop held shows not started.** When a Stop, Stop
  all or Halt held a node's start before it was admitted (or the node waited
  because the simulation was not playing), History records that attempt as
  `not_started` when the hold ends: when the node starts again (its real
  request is then the next attempt), or when the run ends by Program Stop or
  Reset. The attempt runs from when the Program reached the node to the end
  of its hold, and its `error` names the cause (the Stop's fence with its
  `hold_revision`, or `simulation_not_playing`); nothing was sent for it.
  Before, History listed it `stopped` at the moment its start was held.
  When the run ends by Program Stop or Reset, the run status shows such a
  node not started (`idle`) and records no Stop outcome for it; before, it
  showed held. After a Halt, Execute still starts such a node again.
- **A Halt records the end of a node its Parallel ended.** When a Parallel
  ends a running node and a Halt lands before the node's Stop is confirmed,
  the node now shows stopped and its operation is closed during the Halt;
  the Parallel goes on only after Execute. Before, the node showed running
  until Execute.
- **Runtime controls and recovery actions carry operator questions**
  (interface change).
  `manyforge.program_runtime_control_projection` is v11 (was v10): it adds
  `operator_questions` (new `manyforge.program_operator_question.v1`), and
  each `execution_selections.groups[]` row adds `stopped_by` (`program` or
  `null`) and `stopped_by_node_instance_id`.
  `CycleRecoveryActionRequest.action_id` is now any identifier (a lower-case
  letter, then lower-case letters, digits, `_`, `.`, `-`; at most 128 bytes)
  instead of a closed list; the runner checks it against the offer.
  The Kernel records who stopped them: `manyforge.program_execution_scope` is
  v4 (was v3) and adds `program_held_nodes`, `[held node index, requesting
  node index]` pairs for the holds a Program node's own Stop raised (cleared
  by their Run or Resume); a `stop_program_selection` request from the
  Program runner may name `stopped_by_node_instance_id`. The group rows'
  `stopped_by` comes from there.
- **ROS file logging is off.** No ROS node ManyForge launches writes log
  files of its own; only the ROS 2 launch framework's `launch.log` stays.
  Console output and `/rosout` are unchanged. See
  [Development workbench](docs/operations/DEVELOPMENT_WORKBENCH.md#reference).
- **Motion traces in the run's folder.** The operator launcher sets
  `MANYFORGE_MOTION_TRACE_DIR` to `<instance>/current/motion-traces` by
  default, up to 64 MiB of trace files per run. See the
  [Operator runbook](docs/operations/MANYFORGE_OPERATOR_RUNBOOK.md).
- **Program keys navigator.** In the Program tab, key rows use the full width
  and show the key's type and value (`type: <type> - value: <value>`), a
  search box filters the keys, a namespace group shows its keys' names
  without the namespace, and the namespace headers stay pinned while the list
  scrolls.
- **Manager replies up to 400 KiB.** Headless and the Program runner accept
  every Manager reply up to the Manager's one bound, 400 KiB (the largest
  scene plus its envelope); before, Headless refused a reply over 64 KiB
  (`manager_command_response_invalid`), for example the read of a large
  scene. A reply that would be larger is the Manager's own
  `manager_command_response_oversized` refusal.

### Renamed

Names that carried internal milestone codes are renamed. There are no
aliases: an old name is unknown, and an old environment variable is ignored.

- **Program profile** `composable-cell-v1` is now `manyforge-cell-v1`
  (`program_profile`, the node catalog's `min_program_profile`, skills'
  `compatible_profiles`; `composable-cell-v2` is now `manyforge-cell-v2`). A
  Scenario saved with the old profile is refused
  (`scenario_program_profile_renamed`); Upgrade and load, or
  `python3 scripts/convert_scenarios_od369.py <Scenario folder | Program file>`,
  converts it and recomputes the digests and `program_revision`.
- **Error codes:**
  - `i6_command_schema_unsupported` → `gripper_command_schema_unsupported`
  - `i6_gripper_command_scope_unsupported` → `gripper_command_scope_unsupported`
  - `i6_motion_model_group_cardinality_invalid` → `motion_model_group_cardinality_invalid`
  - `i6_preview_capability_command_invalid` → `preview_capability_command_invalid`
  - `i6_preview_primary_motion_invalid` → `preview_primary_motion_invalid`
  - `i6_preview_single_participant_only` → `preview_single_participant_only`
  - `composable_cell_runtime_unavailable` → `runtime_unavailable`
  - `composable_cell_snapshot_client_unavailable` → `snapshot_client_unavailable`
  - `composable_cell_<name>` → `<name>` for `action_span_authoring_unavailable`,
    `blackboard_output_binding_unavailable`, `cycle_manager_unavailable`,
    `cycle_recovery_owner_unavailable`, `deployment_artifact_unavailable`,
    `geometry_node_unavailable`, `logic_node_binding_unavailable`,
    `model_node_unavailable`, `motion_node_unavailable`,
    `motion_scoped_node_unavailable`, `motion_transaction_owner_unavailable`,
    `recovery_node_unavailable`, `runtime_pause_owner_unavailable`,
    `runtime_resource_binding_unavailable`, `simulation_node_unavailable`;
    and, outside the catalog, `kernel_client_binding_unavailable`,
    `program_runtime_unavailable`, `runtime_adapter`,
    `lite6_deployment_authority_unavailable`,
    `lite6_product_smoke_unavailable`, `lite6_commissioning_unavailable`,
    `collision_lookup_probe_requires_docker`,
    `collision_lookup_probe_missing_build`.
  - `program_runner_http_error` → `program_engine_request_invalid` (the
    Program engine's answer to a malformed request, with the decode reason;
    still HTTP 500)

  History records written before keep their old codes as text.
- **Runtime snapshot** `scope.blind_spots`: `program_execution_pending_i6`,
  `component_lifecycle_pending_i7`, `kernel_stop_pending_i8`,
  `isaac_pending_i9`, `real_robot_pending_i10` and
  `tools_and_grippers_pending_i11` are now `program_execution`,
  `component_lifecycle`, `kernel_stop`, `isaac`, `real_robot` and
  `tools_and_grippers`.
- **Environment variables** of `scripts/run-realtime-qualification.sh`:
  `MANYFORGE_RT6_REQUESTED_CPU_AFFINITY`, `MANYFORGE_RT6_REQUESTED_MLOCK` and
  `MANYFORGE_RT6_REQUESTED_SCHED_POLICY` are now
  `MANYFORGE_REALTIME_REQUESTED_CPU_AFFINITY`,
  `MANYFORGE_REALTIME_REQUESTED_MLOCK` and
  `MANYFORGE_REALTIME_REQUESTED_SCHED_POLICY`; its evidence format
  `manyforge.rt6_qualification.v1` is `manyforge.realtime_qualification.v1`,
  its default lane `rt6-local` is `realtime-local` and its source
  `rt6-realtime-qualification` is `realtime-qualification`.
- **Execution host ids:** `manyforge_i6_execution_host` →
  `manyforge_execution_host`, `manyforge_i6_execution_host_worker` →
  `manyforge_execution_host_worker`, `manyforge_i6_native_gripper_host` →
  `manyforge_native_gripper_host`, collision publisher `i6-execution-host` →
  `execution-host`, active control configurations `active.i6.native.arm` →
  `active.native.arm`, `active.i6.native.gripper` → `active.native.gripper`,
  `active.i6.manager_native` → `active.manager_native`.
- **Session stores and journals** (in a fresh `current/` every start; nothing
  to convert): `manyforge.internal.active-bundle-publication-store.i4.v4` →
  `manyforge.internal.active-bundle-publication-store.v4`,
  `manyforge.internal.component-manager.bootstrap-journal.i4.v2` →
  `manyforge.internal.component-manager.bootstrap-journal.v2`,
  `manyforge.internal.component-manager.apply-journal.h1a.v25` →
  `manyforge.internal.component-manager.apply-journal.v25`,
  `manyforge.internal.execution.operation-journal.o1.5.v23` →
  `manyforge.internal.execution.operation-journal.v23`, and the Apply journal
  digest domains `manyforge.component-manager-private-selected-bundle.ua4.v2`,
  `manyforge.component-manager-fence-release-intent.ua4.v2` and
  `manyforge.component-manager-terminal-outcome.ua4.v4` (now without `.ua4`).
- **Build, ledger and test formats:** `manyforge.composable_cell.e1.external_delta_ledger.v1`
  → `manyforge.external_delta_ledger.v1`;
  `manyforge.composable_cell_i2.binding_api_inventory.v1` →
  `manyforge.binding_api_inventory.v1`;
  `manyforge.composable_cell_i2.direct_binding_case.v1` →
  `manyforge.direct_binding_case.v1`;
  `manyforge.i3.retained-consumer-fixture.v3` →
  `manyforge.retained-consumer-fixture.v3`;
  `manyforge.i6.native-execution-fixture.v2` →
  `manyforge.native-execution-fixture.v2`;
  `manyforge.i6.retained_model_lookup_perf.v1` →
  `manyforge.retained_model_lookup_perf.v1`; build manifest key
  `i3_retention_subset` → `retention_subset`; planner portability mapping
  `implementation_changes_in_rp5_6` → `implementation_changes` and status
  `temporarily_unavailable_composable_cell_rebuild` →
  `temporarily_unavailable_runtime_rebuild`; ledger source ids
  `roboplan_0_7_0_ua1_foundation` → `roboplan_0_7_0_foundation`,
  `toppra_0_6_10_ua1_dependency` → `toppra_0_6_10_dependency`,
  `xarm_composable_cell_current` → `xarm_current`.
- **Canonical-empty cell:** the cell id `c1_build_authority_cell` (also the
  development workbench's cell and `canonical-empty-admission.<cell>.json`) is
  `canonical_empty_cell`, and
  `manyforge_deployment/resources/canonical_empty/c1_build_authority.deployment.json`
  is `canonical_empty_cell.deployment.json`.
- **Scripts:** `scripts/lib/composable-cell-runtime-availability.sh` is
  `scripts/lib/runtime-availability.sh` (`manyforge_fail_runtime_unavailable`,
  `MANYFORGE_RUNTIME_UNAVAILABLE_REASON_CODE`,
  `MANYFORGE_RUNTIME_UNAVAILABLE_MESSAGE`).

### Removed

- **The completion acknowledgement is removed (OD-450).** The route
  `POST /api/execution/operations/{id}/acknowledge-completed`, the control
  kind `operation_acknowledge_completed` and the execution host's
  `acknowledge_completed` command (and the engine link request of that name)
  are gone: the Kernel retires every completed operation itself. Request
  key part 9 stays reserved.
- **The build-time node example is removed (`example.check_frame_height`,
  OD-402).** Its package `manyforge_example_nodes`, the extension selection
  and qualification code only it used, and its error code
  `frame_height_outside_range` are gone. Program nodes are built in only.
  The non-operative example folder `examples/external_nodes/` (OD-406) is
  removed too.
- **The simulation-control site file options are removed.** The development
  workbench's `--simulation-control-config` (and `MANYFORGE_DEV_SIMULATION_CONTROL_CONFIG`
  for `compose-dev.sh`), the operator launcher's `--simulation-control-config`
  (`standard`) and `--remote-simulation-control-config` (`isaac`), and the file
  `manyforge_ros_bringup/config/isaac_program_simulation_site.json` are gone:
  nothing read them since the Program engine replaced the Python runner (the
  simulator is part of the execution host). Remove them from launch commands:
  either option is now refused as unknown; the environment variable is ignored.
- **The unused strict real-time profile is removed, with its setting
  `MANYFORGE_RT_RESOURCE_PROFILE` and the scheduler settings only it read.**
  Nothing changes for the normal profile; the setting is now ignored.
- **The Program forensic capture is removed (OD-455).** Nothing produced
  `manyforge.program_diagnostic.v5` since the Program engine replaced the
  Python runner: the route `POST /api/program/diagnostics`, the engine's
  forensic delivery and History's reader of that format are gone; the
  flight recorder (see Fixed) replaces it. On P4 such a record is refused as
  an unknown record (`program_records_frame_invalid`). The error code
  `program_diagnostic_invalid` and the behaviour module
  `manyforge_behavior.program_diagnostics` are gone too. History no longer
  knows the format: a development History folder written by an earlier
  0.4.0 build that holds such rows is cleared, not read (no released version
  wrote History format 10). `GET /api/program/diagnostics/health`
  is `manyforge.program_diagnostic_health.v3`: its top-level delivery
  members describe the engine's standalone records (Program Reset outcomes,
  node counts, flight recorders) in place of the forensic captures;
  `node_attempts` is unchanged.

### Fixed

- **A failed move no longer gets an extra Stop at Reset or Load.** When a
  move had already failed on its own (for example the controller aborted it
  on a path tolerance), the Reset or Load that followed stopped it again.
  That Stop had nothing to stop, but it showed as "Stop n escalated" with a
  motion trace, and the same failure sometimes raised
  `manyforge.motion.execution_fault` on top of its Program failure alarm,
  depending on timing. A Stop now leaves such a failed move alone: its
  effect is already known (OD-463).
- **A runtime collision counts one occurrence per Stop.** Its alarm showed
  two occurrences for one collision, because the stopping and stopped states
  of the same Stop each counted (OD-463).
- **A Reset with both Reload initial scene and Reset robot position.** The
  robot-position step was refused `program_reset_effects_not_settled` because
  the stopped run's operations stayed open until the end of the Reset. The
  Reset now closes the run on the execution host before its scene and
  position steps; each option alone was not affected.
- **Reset robot position failing at random on a two-arm Mock cell.** About
  one Reset in two left an arm without its trajectory controller and the
  cycle at "Robot position unknown after a failed position reset". The
  arm's measured-state source read as missing whenever another reader held
  the cell's route lock at that moment (the observation of both arms
  rebuilds on every controller switch). The source is now read from a
  published snapshot without that lock.
- **New or Load away from an Isaac Scenario while the simulation plays.**
  The Manager refused it `apply_requires_inactive_component` because the
  simulator component was enabled; only stopping the simulation got past it.
  An Apply now leaves a simulator as it is in the Manager too, as the
  Composer and the execution host already did (OD-427).
- **An Apply while an Isaac pose source moves objects no longer leaves the
  cell stuck.** A pose update that reached the execution host while it was
  busy with an Apply step was refused before it was sent, but counted as an
  unknown change to the scene: the scene closed, the Apply ended `unknown`
  (`configuration_preservation_failed`), and every New and Load was refused
  until ManyForge restarted. Such a refusal now counts as no change.
- **A refused Program key write is titled as one.** Its warning said
  "Program Run, Stop, or Reset failed"; key writes, manual results,
  recovery actions and motion Stop or Resume now each have their own title.
- **A refused node `timing` names the authored value.** The refusal of a
  timing a node kind does not accept showed the value as `''` on some
  platforms (x86); it now names it.
- **A move a rule refused before it was sent no longer blocks the robot's
  next move.** When a rule refused a prepared move just as the Kernel's
  periodic check found it, the refused operation stayed open until Reset,
  and the robot's next move (for example a Fallback's recovery move) was
  refused `participant_engine_busy`. The refusal now ends the operation at
  once, and its end becomes visible only together with the robot being
  free, so a move sent right after it is admitted.
- **An incremental build after an update that deletes files.** The
  development workbench's ROS overlay build no longer stops on links to
  source files that were deleted since the last build; it removes them
  from the build tree first.
- A global I/O rule that holds at the final send check no longer leaves the
  move stuck Prepared with its robot blocked: the move ends with its typed
  `rule_holds` refusal, nothing is sent and the robot is free (OD-426).
- **Apply status while a successful Apply is still settling.** Apply status
  already answered `pending` then, but still showed the finished Apply's phase
  and last progress; both now describe the Apply that is still settling.
- **A scene request too large for the execution host is refused,**
  `native_projection_rpc_bound_exceeded`, instead of ending the execution
  host and the application.
- **The look-ahead checks the other robots where they are now.** It had been
  checking with the path only, without the peers' live positions.
- **The runtime collision look-ahead no longer briefly reads an older
  trajectory progress.** Rarely, while progress updates arrived quickly, one
  read could return a newer position and the next an older one.
- **Reference validation works for a Deployment that relies on defaults**
  (it reported "unavailable" for such a Draft).
- **Viewer:** a group stopped by a Program node no longer stretches the Motion
  panel over its neighbour; scene meshes without normals or material are
  shaded like primitives.
- **Export of a Deployment with `package://` model resources.** Export
  refused every such Scenario ("invalid transfer shape"); it now copies the
  resources into the exported project, which loads and activates on its own.
- **New empties the Scene again.** Since 0.3.0 each New removed only one
  object from the Scene: the Program Runner's check of each removal's receipt
  expected the wrong request key, so the clear stopped after the first object
  and reported nothing. The 3D view also kept the previous Scenario's
  objects, with "Applied robot model unavailable": Composer and the GUI
  refused the empty cell's robot-model data (also seen with a Deployment of
  only I/O devices). Revert was offered right after New with nothing to
  revert.
- **No spurious collision Stop from a busy progress cursor.** A reader of the
  motion progress cursor gave up after three attempts overlapped by writes
  and reported the cursor invalid; the collision lookahead then Stopped an
  active motion as a collision, and a take-over could be refused. A read now
  retries until it gets a published cursor (retries only while writes
  complete during it); seen live and in the TSan nightly.
- **A Scene clear that fails is shown:** New ends failed with *Scene clear
  failed*, *Scene partly cleared* or *Scene clear outcome unknown*, and a Load
  stops at its New.
- **An Apply reports success only once the cell takes the next request.** An
  Apply was reported `succeeded` while the Manager still held its Apply
  claim, so a request in that short window was refused `authoring_not_ready`
  (for example the Scene clear of a Load right after another Apply). Apply
  status and its replay now answer `pending` until the claim is released.
- **xArm: Enable after an e-stop works the first time, and the control loop
  no longer stalls.** The vendor hardware plugin switched every controller off
  and on by itself from its control loop at each change of the robot's
  readiness, blocking the loop for about 1 s each time, racing ManyForge's
  Enable ("already active") and switching the trajectory controller on without
  an Enable. Its requests now go to a stand-in in the execution host that
  answers at once without effect, and ManyForge switches the controllers
  itself: off when a status report shows the robot not ready (e-stop, error,
  takeover), on only at Enable. The 3 s wait for the plugin's cycle at Enable
  and after a TCP offset is gone; during a TCP offset in a Program the
  controllers stay on. The vendor driver is unchanged.
- **A Stop during the xArm's wait for a status report after a re-arm or a TCP
  offset** now ends with `component_action_interrupted_by_stop`.
- **E-stop warning:** a pressed e-stop shows as a warning notice with a link to
  Components.
- **Operator hold texts corrected** (behaviour unchanged). Without
  intervention a node failure goes to the node's parent (a Fallback can catch
  it); only an uncaught failure ends the run. Retry and Continue release the
  hold's own motion groups (with `intervention_stop_scope: all`, also the
  groups no other hold owns), not all motion. The Reset offered with a held
  node is the Program's Reset, which ends the run. `intervention_stop_scope`
  is now documented.
- **Two busy refusals have catalog entries.** The execution host's refusals
  `execution_submission_lane_busy` and `execution_scene_read_lane_busy` were
  sent without catalog wording; both codes now have their catalog entries.
- **A speed change no longer waits for an Apply or a component recovery.**
  During an Apply it is refused at once, `apply_in_progress` (no motion runs
  then), and the Motion panel's Velocity slider is disabled with the reason.
  While a transport recovery or a driver restart reconfigures the cell, the
  change is taken at once (latest value wins), and a speed change being
  applied can no longer make an Apply fail. A speed change sent on the
  execution host's ordinary command socket is refused
  `execution_ordinary_command_unsupported`; it belongs on the control socket.
- **The speed you set survives an Apply that rebuilds a robot.** A rebuilt
  robot's next motion had started at 100%; it now starts at the speed set
  before the Apply. A robot removed from the cell forgets its speed setting.
- **A Stop during a motion's acceptance no longer ends in a false component
  fault.** When the motion's cancel was already confirmed, the Stop sent it a
  second time and then waited for a confirmation that never came; it now
  uses the confirmation it already has.
- **A failed Parallel names the failure that ended it.** With two held
  failures in one Parallel, Continue on one of them fails the Parallel; the
  run's reason and its History record now name that node, not the other one,
  and the other node's held failure and its offer end with the Parallel.
- **Running-since and wait read times are exact.** The run status's
  nanosecond times when a node started running and when a wait last read its
  value were rounded to about 256 ns; they are now sent exactly, like the
  other UTC times.
- **A held failure a Parallel ends is resolved like Continue.** When a
  Parallel fails while another of its nodes holds a failure, that node's
  failed operation is now closed and only its own motion groups are
  released, as Continue does; the next motion on those groups runs. Before,
  its offer ended but its groups stayed stopped. A failed manual result now
  names its node as the run's reason, like Continue.
- **Composer names a stopped robot one way.** A node or group a Stop has
  stopped shows "Stopped" everywhere (before: "Waiting for Run" on the
  canvas, "Stopped" in the Motion panel), and its hint says to press
  Resume. A halted run shows "Halted" (before: "Stopped"), and a run that is
  over shows "Ended · stopped", "Ended · succeeded" or "Ended · failed". A
  group's Stop button keeps the label Stop (disabled) once the group is
  stopped. "Waiting for Run" now means only a group not started yet.
- **A node shows Stopping until its Stop is recorded.** A node whose motion
  or gripper command a Stop is ending shows the new node status `stopping`
  (Composer: a dashed border in the held colour, "Stopping") from the
  Stop's acceptance until its stopped operation is reported, then held;
  its group shows Stopping and offers no Resume
  (`selected_motion_is_stopping`) meanwhile. Before, the node showed
  running and Resume was offered before the Stop was recorded.
- **A timer, wait or question a Program Stop or Reset ends is
  interrupted.** History records such an attempt `interrupted` with
  `program_node_interrupted`, like a motion or an I/O wait; before, it was
  `stopped` with no error. An attempt a Stop, Stop all or Halt held, and
  that runs again on Resume, stays `stopped`.
- **A Stop fence's refusal is typed.** A start or scene edit refused by a
  Stop fence arrives with the fence's own code
  (`program_node_stop_fence_active`, `program_run_stop_fence_active`) and
  the Stop's `hold_revision`; the node is not started, for a motion too
  (before, a motion failed `owner_request_failed`).
- **Resume and Reset work on a stopped servo gripper.** After a Stop all or
  Halt that stopped a servo gripper's command (for example the Robotiq
  2F-85), Resume was refused `execution_command_invalid` (the gripper
  element served no recovery or Reset of its operation); the gripper's
  operation is now recovered and reset as a robot's.
- **A pneumatic gripper a Stop holds is held.** A pneumatic gripper command
  that a Stop, Stop all or Halt ends shows Stopping, then held (before:
  interrupted, or still running while halted); History records that
  attempt `stopped` when it runs again on Resume (before: `interrupted`).
  Once its valves are written, the gripper's position record is admitted
  under a Stop, Stop all or Halt and completes, and the node succeeds while
  held; before, a Stop just before the record failed the node
  `program_node_stop_fence_active` and the run failed. A Stop or
  Halt landing while the gripper's position record was being prepared no
  longer leaves that record waiting forever (the node stayed running and a
  Reset never ended the run); the record completes, as decided for a
  command whose valves were written.
- **A node that completes as a Halt lands shows its result.** A servo or
  pneumatic gripper command (or a motion) that completed by itself while
  the run was halting showed Stopping, or Running, until Execute, and the
  Halt never settled; it now shows its real result at once.
- **A Stop of a motion whose planning just failed no longer latches the
  cell.** When a Stop landed while the Kernel's reconcile pass was still
  finishing the motion's failed planning (nothing was sent), the Stop took
  the motion as possibly moving, could not confirm it at rest and latched
  the robot "Stop unconfirmed"; every later Start was refused
  `cell_latched`. Such a motion now has nothing for the Stop to contain.
- **A gripper command a Stop all or Halt ends no longer fails the run.** The
  execution host could send a command's `interrupted` result ahead of the
  fact that its node was held, when the Stop landed while it was reading its
  facts; the Program then took the interruption as the node's failure and the
  run failed. The result now always follows the fact that shows the Stop.
- **Continue is offered after a Stop all or Halt during a failure hold.**
  On the Mock lane, a Stop all or Halt while a node held its failure left
  Continue and Retry disabled (`failure_pause_containment_unconfirmed`)
  although the containment had been confirmed; the offer now updates.
- **Execute after a Halt keeps its History record.** Each Execute after a
  Halt lost its run event (`History lost 1 records
  (activity_record_invalid)`): the event named its run twice. The
  `halt_resumed` event of the runtime controls no longer repeats
  `program_run_id`.
- **The next motion on a robot is no longer refused busy.** The Kernel
  now retires every completed operation itself, as it already did for manual
  moves and the pneumatic gripper's position record: once the controller has
  reported the completion and nothing is in flight, it frees the robot, with
  no request from the Program and no added wait. A following motion on the
  same robot can no longer meet the previous operation still resident and
  fail `participant_engine_busy`. History keeps the operation's acknowledged
  event, now with a Kernel source. A servo or pneumatic gripper node succeeds
  on its command's result; a later cleanup failure leaves that operation
  intervention-required, as for motions. A cleanup refused only for now
  (for example while the controller still publishes its result) is retried
  on the operation's next change (OD-450).
- **An admission for another group no longer blocks Resume.** Resume of a
  set of groups is refused `program_run_admission_pending` only while a
  node of those groups is being admitted; before, any admission in the run
  blocked it. The Resume offer follows the same rule (OD-451).
- **History answers while it is writing.** History reads (the event list,
  summaries, export, details, failure captures and value lists) use their
  own read-only connection to the History file and no longer wait for the
  writer: a query answers from the last committed records even while a
  write or a checkpoint is held up by a slow disk. Before, every read waited
  for the writer's disk work, up to the API's timeout (OD-454).
- **An idle robot clears "stop unconfirmed" on its own.** After a Stop that
  was not confirmed at rest, the execution host passes the robot's next
  state report to the Kernel even when nothing changed, so a robot that was
  already idle clears the mark, and the latch, with its controller's own
  idle report. Before, the latch stayed until the robot's state changed
  (OD-452).
- **A waiting node reacts within a few milliseconds of its input.** The
  execution host now sends the engine only the facts whose source changed,
  in the order the changes were made: an input that meets a Wait for input
  reaches the engine without first reading every other fact. Before, every
  change re-read all facts, and the Reset-position capability alone took
  5 to 15 ms per read, so a wait ended 14 to 19 ms after its input on the
  laptop (C4). The Reset-position capability no longer reads the arm's live
  joint sample to say "available"; the move back still checks it and
  refuses with `reset_position_raw_source_unavailable` (OD-456).
  Cell-admission changes (claims, route recovery, Manager liveness), the
  journal's queue-full level, a repeated internal fault and the disk
  refusal of the Reset's move back are marked at their source, and every
  mark is posted after the Kernel's locks are released; this fixes the
  startup Scenario refused `authoring_not_ready` after an Apply.
- **Tight loops no longer flood History; History keeps what debugging
  needs (OD-455).** A Program loop of instant nodes wrote one History row per
  attempt, about 1,100 rows a second on Thor and the Orin, which filled
  History's queue and raised the disk Halt (OD-215). Now the successful
  attempts of an instant node (Timer, Check condition, Set value, Check
  value: a catalog kind whose `execution.owner_api` is `orchestration.clock`,
  or `orchestration.blackboard` without an awaited result) and its failed
  checks are counted per node in `manyforge.program_node_counts.v1`
  (History event `program_node_counts`, kept with the node attempts): one
  row per run every 5 s while such nodes run, one at the run's end and one at
  each flight-recorder save, each with the node's succeeded and failed counts
  and its first and last time in the window (a window with more than 512
  such nodes is split in parts). Every other attempt keeps its
  `program_node_attempt_finished` row: motions, gripper, I/O writes, Set TCP,
  scene nodes, waits, and every interrupted, stopped, preempted or not
  started attempt. The engine also keeps each run's last 200 attempts,
  instant ones included, in memory and saves them as
  `manyforge.program_flight_recorder.v1` (History event
  `program_flight_recorder`, WARN, important) when the run fails, takes a
  failure pause, is touched by a Stop or Halt (once per Stop event) or the
  cell latches, with the window and totals of the counts at that instant
  (their nodes are in the count rows saved with it, so its size does not
  grow with the Program); History opens a failure capture on it, so the
  rows before it stay protected. History shows a count row's nodes as a table, and a
  flight-recorder capture's trigger, attempts and counts in the failure
  captures panel.

### Known issues

- **A Program key write sent as the run changes is refused.** A write names
  the run revision the Composer last showed; when a hold changes in the same
  instant (for example as robots start), the write is refused
  `program_runtime_control_stale` and nothing is written. Write the value
  again.
- **History count rows in very fast loops.** A 5 s count window drops count
  rows (counted and logged) only when more than about 8,000 different instant
  nodes run in it.
- **Network card resets on NVIDIA Thor.** Thor's Realtek `r8126` network card
  occasionally resets (link down for about 3 s). With a real robot connected
  through it, the robot's joint, I/O and status streams stop for those seconds,
  and ManyForge raises component faults that block motion. Candidate checks:
  the cable and switch port, then a newer `r8126` driver.
- **The rare stock `ros2_control_node` freeze** at Load teardown (0.2.0) is
  still open, with no root cause recorded.

## 0.3.1 – 2026-11-19

### Added

- **A ready-made ROS image.** GitHub builds the workbench's ROS image for
  amd64 and arm64 (Jetson AGX Thor and Orin, JetPack 7.2.1) and publishes it
  as `ghcr.io/pastoriomarco/manyforge-ros`; `./scripts/compose-dev.sh pull`
  uses it instead of building it locally (about an hour). Building from
  source stays available (`build`). The image holds only ROS and
  dependencies; ManyForge's own programs still build at first start.
- **Third-party notices.** `THIRD_PARTY_NOTICES.md` lists every component the
  image redistributes with its licence as its owner declares it; the owners'
  licence files are in the image under `/usr/share/licenses/manyforge-image/`.
- **Nightly ROS CI.** The ROS integration and Mock-lane suites run nightly on
  the published image.
- **Overview cards** at the top of the README.

### Changed

- **Operator mode builds its frontend from the checkout.** Composer serving
  the built GUI (port 9000) no longer falls back to a frontend baked into the
  image: the workbench build step builds it from the mounted source (only when
  it changed), and an operator start without a built frontend is refused with
  the missing file named. `--composer-static-dir` still overrides it.
- **ROS image 1.85 GB smaller** (4.07 GB): files get their owner where they
  are created and source trees are build-only mounts; same content.
- **The debug export's motion trace reaches back about three times further
  (OD-314).** Controller samples are kept as compact rows in the same 1 MiB:
  2,340 samples, about 15 s at 150 Hz for one arm (about 8 s for two),
  instead of about 5 s. Recording a sample no longer allocates memory or
  copies unexported fields; the export format is unchanged. A debug export
  file may now be up to 5 MiB (was 3 MiB).
- **The development workbench builds its native programs in one tree.** The
  execution host, worker, Manager and both Python modules build together, so
  a clean native build compiles 42 % fewer files (about 21 % faster on a
  Jetson AGX Thor). Programs are built Release with debug symbols, so crash
  backtraces name functions and lines.
- **Faster execution-host answers.** `targets` re-verifies the Stop metadata
  from disk only when a file changed; the Program Runner asks the host for
  Reset-position availability once per published status instead of two or
  more times, and not at all for run readiness; the host no longer clears a
  1 MiB buffer per request; the controller-state callback allocates less.
  All host threads have names, visible in traces.
- **Composer:** the 3D viewer encodes each frame once per delivery, and the
  Program graph recolours on status updates without recomputing its layout.
- **Development image:** based on Ubuntu 24.04 (the same base and compiler
  as the ROS image), instead of Debian 12.

## 0.3.0 – 2026-11-18

### Breaking changes

- **Manager Apply records carry only the fence's component scope (OD-281).**
  In `GET /api/manager/status` (and the Manager status stream's `manager`
  section) `apply.records[].fence.scope` is now
  `{"controllable_component_ids": [...]}`; its `domains`, `bindings` and
  `resources` are gone (nothing read them; the Manager's Apply journal keeps
  them), and `apply.records[].prepared_activation` is `null` on every record
  except the one of the Apply that installed the active configuration (the
  only one read; the Apply journal keeps every receipt, and
  `GET /api/manager/apply/status` still reports each Apply's prepared
  activation identity). The `manager` section stays within the status frame's
  409,600 bytes, the limit a default host's socket allows. A cell whose
  Manager data exceeds it cannot be loaded: Load, Apply, Revert and Program
  activation are refused with `manager_status_section_oversized` ("Manager
  data too large to send") instead of `manager_projection_unavailable`, and
  the Manager tile is offline with that reason instead of
  `source_freshness_unknown`. When the Manager is not answering (no new
  status tick for 2 s), its tile is offline with `manager_status_unavailable`
  instead of waiting with `source_stale` (OD-284); a reconnect to a Manager
  whose loop is held no longer counts as an answer.
- **Deployment Apply, Revert, Load and New answer when they are accepted.**
  `POST /api/deployment/apply`, `/api/deployment/revert`, `/api/scenario/load`
  and `/api/scenario/new` require a `request_key` and reply
  `manyforge.apply_command_reply.v1` (the command's row) once their checks
  that refuse before any effect have passed; those refusals keep their reply.
  The outcome, with its typed code and the component rows, is the row's
  `end`, published as `apply_commands` in the Composer's control state
  (`manyforge.composer_headless_state.v4`) and in
  `GET /api/deployment/workspace` (`manyforge.composer_deployment_workspace.v2`).
  The same `request_key` sent again returns the same row and runs nothing.
  An activation preparation refused after acceptance now ends the row
  `refused` instead of a 409 reply. *Integrators:* send a `request_key` and
  read the outcome from `apply_commands`; Load's reply no longer carries the
  workspace, its path or diagnostics (read the workspace).
- **Program Apply and Program Revert answer when they are accepted.**
  `POST /api/program/apply` and `/api/program/revert` reply
  `manyforge.apply_command_reply.v1` (kinds `program_apply`,
  `program_revert`) instead of `{status, headless, workspace}` with 202/200.
  Their row ends once the Manager accepted the Apply (or it was already
  applied); the ended row's `step_source` names that Manager Apply
  (`apply_id`, `apply_generation`). They now hold the one Apply slot, so one
  sent during another Apply, Load or New is refused `apply_in_progress` at
  once. Refusals found while preparing (for example
  `scenario_revert_requires_deployment`) end the row `refused` instead of a
  409 reply.
- **Program commands answer when they are accepted.** Execute, group Run and
  Resume, handover, Execute after Halt, Discard Halt, Reset, Program-value
  writes, manual results, recovery actions and stored-value edits reply
  `manyforge.program_command_reply.v1` (the command's row) on the Headless API
  and through the Composer, instead of the run projection,
  `manyforge.program_cycle_reset_result.v1`,
  `manyforge.program_runtime_control_result.v2`,
  `manyforge.cycle_recovery_result.v3` or `manyforge.persistent_key_edit.v2`.
  The step and the outcome are the row in `runner_commands` of
  `GET /api/cycle/status`; the run Execute started is read there too. The
  receipt is `manyforge.execution_command_receipt.v3`: it always names the
  `request_key` (WebSocket commands too) and carries the runner's row in
  `command`; the control WebSocket is `manyforge.execution_control.v4`. The
  Headless API no longer limits its wait for the runner's answer to 30 s.
  *Integrators:* read outcomes from the status, not the reply.
- **Activation preparation answers when it is accepted.**
  `POST /api/activation-preparations` requires a `request_key` and replies
  `manyforge.activation_preparation_reply.v1` (its row, with
  `captured_input_digest`); its step and end are published as
  `activation_preparation` in `GET /api/cycle/status`, and the prepared
  activation is read with `GET /api/activation-preparations/{captured_input_digest}`
  once the row ended `succeeded`. The preparer's own 120 s limit stays.
- **The Composer no longer gives up on a running command after its Headless
  time limit.** Runner commands, stored-value edits, control commands,
  activation preparation and the Apply's Manager submissions wait for their
  answer with only the connection bounded; the Apply's Program Reset is
  followed to the end of its row, with no Apply bound; the Composer follows
  an activation preparation through its published status, with no 30 s limit.
- **Waits on the execution host and the Program runner end at the true
  answer (OD-214).** The Headless API limits only the connection to the
  execution host (commands, Stops, reads and cell-admission claims); a
  request then waits for the host's answer instead of failing
  `execution_owner_unavailable` or an unknown claim after 10 s while the host
  completes it. The Program runner does the same for its cell-admission
  claims (Execute, Reset) and for what it sends off the Program tick: output
  and valve writes, the pick/place planning request, Execute's run capture,
  the handover's read and Reset's position reset. Its requests made from the
  Program tick (motion and gripper starts, Set TCP, cancels, Program-value
  publication, I/O reads, rule activation and the others) keep their 30 s
  limit. A closed connection still gives the unknown outcomes. A Reset of a
  running Program stays in its `stopping` step until the run settles, instead
  of ending in recovery required after 30 s. A stopped node whose state cannot
  be read waits until it can be (or until Reset), instead of failing
  `stopped_node_state_unreadable` after 30 s. The Headless API's read of the
  cycle state before it forwards a command waits for the runner's answer.
  After a committed Apply, the initial scene is prepared once the authoring
  admission opens, instead of failing `program_scene_preparation_failed`
  after 30 s.
- **Every accepted New publishes the end of its Scene clear (OD-239).** In
  `scene_clear` of `GET /api/cycle/status`, an Apply without a Program whose
  clear cannot begin now ends `failed` (reason `scene_clear_failed`, with the
  typed cause in `details.reason`), for example when its committed Apply or
  Applied Program cannot be read or does not match, or when no Program runner
  is configured; one replaced by a later Apply before its clear began ends
  `superseded`. Before, these Applies published nothing. A status never
  replaces the status of a later Apply. New and Load in the Composer wait
  for the clear's end with no time limit (before: the Apply's bound); the
  wait also ends when `scene_clear` names a later Apply or a direct clear,
  which replaced the Apply's status, or when the status cannot be read.
- **The Manager's state reaches the Headless API over a kept local
  connection, not through files.** The Manager no longer writes
  `manager-source.json`, `logical-scene-source.json`,
  `scene-runtime-source.json` and `viewer-pose-sessions.json`, and the
  `current/publications/` folder is gone. It serves the same state from
  memory on its own socket, `manager-status.sock` in its run root: the whole
  state when a reader connects, then each part when it changes, and a
  keepalive every 500 ms while its main loop runs. The Manager counts as
  "not answering" (`manager_status_unavailable`, which replaces
  `manager_source_stale`, `logical_scene_source_stale` and
  `scene_runtime_source_stale`) at once when the connection ends, or when its
  main loop shows no new tick for `--freshness-ms` (default 2000); Load,
  Apply and every Deployment edit stay refused meanwhile, as before. The
  codes that only file reading produced (`*_publication_time_in_future`,
  `*_receiver_age_saturated`, `*_source_identity_mismatch`) are gone. The
  runtime snapshot is now `manyforge.headless_runtime_snapshot.v3`: its
  `receiver_age_ns` is the age of the Manager's last loop tick, and
  `source_observed_at_ns` changes only when a section's content changes.
  *Integrators:* drop `--projection-root` from the Manager and the Headless
  API (it is refused as an unknown option); tools that read the four files
  must read the runtime snapshot from the Headless API instead.
- **Every start begins with an empty cell, in both launchers.** The Manager
  no longer recreates the last Applied runtime or resumes anything from a
  previous run; the operator launcher no longer restores the last Applied
  Scenario. `--project` (workbench) still works: Composer starts once the
  Manager's empty baseline is ready and Loads the project the ordinary way.
  *Integrators:* Load the Scenario after every start, or pass `--project`.
- **Any application process exit ends the application.** The Manager starts
  Headless, the Program runner and Composer itself, watches them and the
  execution host, and ends the whole application when any of them exits; it
  never restarts a process or replaces the execution host in place. A new
  host build therefore needs a full stop and start. *Integrators:* treat the
  Manager's exit as the end of the application and start it again; a process
  supervisor must not restart single ManyForge processes.
- **Cell-admission claims carry no request digest.** A claim and its release
  no longer have `request_payload_digest`; `owner_transaction_id` is an
  integer (the run number, Apply id or operation number) for Program-cycle,
  Manager-Apply and manual-operation claims and `null` for every other claim.
  `POST /api/program/authoring-transactions` takes `request_key`,
  `source_label`, `application_start_id` and `expected_admission_generation`
  only; a body with `request_payload_digest` or `owner_transaction_id` is
  refused (422). Reusing an authoring request key with the same expected
  admission generation after its claim was released returns
  `request_result_expired`, whatever the content.
- **The operator launcher's `standard` start stays in the foreground.** It
  prints `started` once every owner reports ready, then waits for the
  application's whole life and prints `stopped` when it ends. When the
  Manager ended the application because a process exited, `start` fails with
  `application_exited` (exit status 73). `stop` from another shell asks the
  running Manager to end the application. *Integrators:* run `start` under a
  terminal or service manager, not as a command that returns.
- **Operator instance layout v2** (`manyforge.cell_instance_layout.v2`):
  `data/` (saved data: persistent Program values in
  `data/program-runner/persistent-keys.v<N>.json`, Composer settings in
  `data/composer/`, the Program workspace in `data/program-workspace/`),
  `history/`, `operator/` (launch record and lock), `current/` (one start's
  running state), `previous-runs/` and `session-reports/`. A v1 instance
  (`state/` and `run/`) is refused with `cell_layout_invalid` and is neither
  opened nor converted. *Integrators:* start a new instance (another
  `--instance-id` or `--state-root`); to keep persistent Program values, copy
  the old `state/program-runner/persistent-keys.json` into the new instance's
  `data/program-runner/` as `persistent-keys.v<N>.json` (N from its
  `schema_version`) before its first start.
- **Previous runs are kept in `previous-runs/`, in both launchers.** At each
  start the previous `current/` moves to `previous-runs/<id>` before any
  process starts. Previous runs are pruned to five runs, counting the current
  one, and to 2 GiB of archived runs and older History files together, oldest
  first; the newest archived run and the current History file are never
  deleted. A development state root that still holds `previous-sessions/` (or
  any other entry the launcher does not know) is refused and left unchanged.
  *Integrators:* move `previous-sessions/` out of the state root, then start.
- **History trouble no longer blocks motion, and History has no reconcile.**
  A record the event history cannot take or write (a full queue, a failed
  write, or a record that cannot be made into a History entry) is dropped and
  counted. It no longer makes the alarm state unavailable, so it no longer
  refuses Run, Resume, Execute or recovery. While History is losing records
  it raises the alarm `manyforge.runtime.history_missing_records` ("History
  is missing records"). That alarm gates nothing, needs no acknowledgement
  and clears once History has written its queue empty again.
  `POST /api/execution/history/reconcile`, its Composer route and the CLI
  command `reconcile-historian` are removed, with the
  `manyforge.historian_reconciliation.v1` reply, the
  `historian_health_reconciled` History event
  (`manyforge.historian_health_reconciliation_event`) and the error code
  `historian_delivery_unavailable`. `GET /api/execution/history/health`
  stays: `available` is false only while History is losing records and
  `delivery_failure_count` counts dropped records. *Integrators:* stop
  calling the reconcile route; read the alarm or the History health instead.
- **Effectful HTTP requests carry a `request_key`.** Every HTTP request that
  changes something carries `request_key`: 16 random bytes as 32 hexadecimal
  characters (upper or lower case accepted; ManyForge writes lower case).
  Without it the request is refused with `request_key_required`, with an
  invalid one with `request_key_invalid`, both before any effect. A Stop
  never needs one: a Stop without a valid key is still accepted under a key
  Headless makes. Resending the same key with the same request returns the
  first answer. WebSocket commands carry no key; the control session number
  and client sequence identify them. `request_id`, `request_owner_epoch` and
  `correlation_id` are gone from every Headless API request and reply (the
  assistant provider contract keeps its own `requestOwnerEpoch`, the id of
  one AI-tab page). *Integrators:*
  generate one fresh key per new request and reuse it only to resend that
  request.
- **Requests that name an id carry the application start identity.** Each
  start has one identity, `application_start_id`: 16 lowercase hexadecimal
  characters, made by the Manager and given to every process. An HTTP request
  that names an id made during a start (operation, Stop, run, node attempt or
  Apply number) carries it, in the JSON body of a `POST` or as a query
  parameter of a `GET`. Missing, an ordinary request is refused with
  `start_identity_required`; another start's, with
  `stale_application_start_id`; a read naming another start's id answers as for
  an unknown id. An operation Stop with a missing or wrong identity is
  accepted as Stop all. Run, Stop all and Halt name no id and need none. *Integrators:* read `application_start_id` from any reply that names
  an id (or from the control session's `server_hello`) and send it back.
- **Documents name the start once, at their top level.** The per-section and
  per-record copies of the start (`projection_owner_epoch`,
  `source_owner_epoch`, `selection_source_owner_epoch`, the alarm and
  overview `owner_epoch` members, the overview basis `*_owner_epoch` members,
  `scene_owner_epoch`, `viewer_owner_epoch`) are gone from every Headless and
  Composer document. The runtime snapshot names its start as
  `application_start_id` (formerly `projection_owner_epoch`). The viewer
  snapshot upload header is `X-ManyForge-Viewer-Application-Start-Id`, and
  the snapshot request's frame names `applicationStartId`. The History
  filter `source_owner_epoch` is removed (see "History filters by start").
  *Integrators:* read the document's or the session's top-level
  `application_start_id` instead.
- **Ids made during a start are integers.** Operation, Stop and Apply numbers
  count up from 1 in each start; node attempts are numbered from 1 within
  their run. A reply that names an
  operation, Stop or run number, or a request key, also carries
  `application_start_id` and a short `display` form, for example `3f9a/op7`,
  `3f9a/stop12` or `3f9a/s4.118` (control session 4, sequence 118); the
  first four characters are the start identity's. Controller goal ids are
  16 bytes (operation number, participant ordinal, generation).
  *Integrators:* store ids as integers together with their start identity.
- **Control protocol v3 and new wire and file formats.** The control
  WebSocket's `server_hello` carries `application_start_id` and an integer
  `control_session_number` (replacing `control_session_id` and
  `receiver_incarnation`); commands no longer carry `correlation_id` or
  `expected_semantic_owner_epoch`; `resync_required` is gone. The bumped
  formats (older versions are refused):

  | Format | Before | Now |
  | --- | --- | --- |
  | `manyforge.execution_control` (WebSocket) | v2 | v3 |
  | `manyforge.execution_command` (public command) | v1 | v2 |
  | `manyforge.execution_command_receipt` | v1 | v2 |
  | `manyforge.execution_control_projection` | v1 | v2 |
  | `manyforge.execution_command` / `_response` (execution host) | v3 / v4 | v4 / v5 |
  | `manyforge.manager_command` / `_response` | v1 / v2 | v2 / v3 |
  | `manyforge.execution_event_stream` | v1 | v2 |
  | `manyforge.execution_event_page` | v2 | v3 |
  | `manyforge.execution_stop_status` | v1 | v2 |
  | `manyforge.execution_control_state` | v7 | v8 |
  | `manyforge.kernel_recovery_assessment` | v1 | v2 |
  | `manyforge.historian_event`, `_page`, `_detail`, `_event_summary`, `_summary_page` | v2 | v3 |
  | `manyforge.operation_journal_record` | v9 | v10 |
  | `manyforge.operation_history_event` | v1 | v2 |
  | `manyforge.historian_retention` | v2 | v3 |
  | `manyforge.client_incident_event` | v1 | v2 |
  | `manyforge.operator_alarm_snapshot` | v2 | v3 |
  | `manyforge.component_overview` | v2 | v3 |
  | `manyforge.applied_program_selection` | v4 | v5 |
  | `manyforge.committed_scenario_activation` | v4 | v5 |
  | `manyforge.manager_deployment_candidate_receipt` | v2 | v3 |
  | `manyforge.authoring_submission_outcome` | v1 | v2 |
  | `manyforge.composer_reset_apply_context` | v1 | v2 |
  | `manyforge.workbench_previous_session` | v1 | v2 |
  | `manyforge.cell_instance_layout` | v1 | v2 |
  | `manyforge.active_tcp_change` | v2 | v3 |
  | `manyforge.target_observation` / `_query` | v2 | v3 |
  | `manyforge.execution_identity` | v2 | v3 |
  | `manyforge.execution_observation`, `_frame` | v4 | v5 |
  | `manyforge.execution_observation_credit` | v1 | v2 |
  | `manyforge.direct_control_motion_preview` | v4 | v5 |
  | `manyforge.direct_control_capability_command_preview` | v2 | v3 |
  | `manyforge.execution_targets` | v4 | v5 |
  | `manyforge.manager_source` (Manager status section) | v1 | v2 |
  | `manyforge.composer_headless_state` | v2 | v3 |
  | `manyforge.composer_authoring_effect` | v1 | v2 |
  | `manyforge.incident_context` | v1 | v2 |
  | `manyforge.program_run_status` | v4 | v5 |
  | `manyforge.program_run_capture` | v2 | v3 |
  | `manyforge.program_run_execution_capture` | v1 | v2 |
  | `manyforge.program_run_index` | v2 | v3 |
  | `manyforge.program_run_admitted_speeds` | v1 | v2 |
  | `manyforge.program_runner_health` | v1 | v2 |
  | `manyforge.program_runner_liveness`, `_status` | v1 | v2 |
  | `manyforge.launch_instance_status` | v1 | v2 |
  | `manyforge.program_node_availability` | v1 | v2 |
  | `manyforge.program_control_state` | v2 | v3 |
  | `manyforge.program_runtime_controls` | v3 | v4 |
  | `manyforge.program_runtime_control_projection` | v9 | v10 |
  | `manyforge.program_runtime_control_result` | v1 | v2 |
  | `manyforge.cycle_recovery_offer` | v5 | v6 |
  | `manyforge.cycle_recovery_result` | v2 | v3 |
  | `manyforge.program_reset_effect_settlement` | v1 | v2 |
  | `manyforge.persistent_key_edit` | v1 | v2 |
  | `manyforge.program_diagnostic` | v4 | v5 |
  | `manyforge.program_model_attempt` | v1 | v2 |
  | `manyforge.program_failure_condition` | v1 | v2 |
  | `manyforge.program_operation_query` | v2 | v3 |
  | `manyforge.program_execution_scope` | v2 | v3 |
  | `manyforge.program_execution_selection` | v2 | v3 |
  | `manyforge.program_node_motion_attention_check` | v1 | v2 |
  | `manyforge.program_node_correction_preview`, `_intent` | v2 | v3 |
  | `manyforge.program_node_correction_preview_request` | v1 | v2 |
  | `manyforge.program_bbkey_publication` | v1 | v2 |
  | `manyforge.io_watch_request` | v2 | v3 |
  | `manyforge.io_watch_scope_release` | v1 | v2 |
  | `manyforge.mock_io_input_request` | v2 | v3 |
  | `manyforge.mock_io_node_start` | v2 | v3 |
  | `manyforge.mock_io_node_end`, `mock_io_run_pause` | v1 | v2 |
  | `manyforge.prepared_operation_participant` | v3 | v4 |
  | `manyforge.prepared_participant_stop_plan` | v1 | v2 |
  | `manyforge.resolved_participant_stop_scope_policy` | v1 | v2 |
  | `manyforge.volatile_motion_trace` | v1 | v2 |
  | `manyforge.motion_trace_file` | v1 | v2 |
  | `manyforge.headless_runtime_snapshot` | v1 | v2 |
  | `manyforge.scene_projection` | v1 | v2 |
  | `manyforge.node_environment_projection` | v2 | v3 |
  | `manyforge.source_model_projection` | v3 | v4 |
  | `manyforge.assistant_mode_projection`, `assistant_mode_index` | v2 | v3 |
  | `manyforge.manager_status_projection`, `manager_graph_projection`, `manager_diff_projection` | v1 | v2 |
  | `manyforge.operator_alarm_metrics` | v1 | v2 |
  | `manyforge.operator_alarm_motion_attention` | v3 | v4 |
  | `manyforge.operation_event_snapshot`, `operation_event_source_quality` | v1 | v2 |
  | `manyforge.source_snapshot` (source publication files) | v1 | v2 |
  | `manyforge.program_snapshot_source` | v1 | v2 |
  | `manyforge.viewer_pointcloud_status` | v2 | v3 |
  | Operation journal schema | 20 | 23 |
  | Program cycle journal schema | 10 | 11 |
  | Manager Apply journal schema | 22 | 23 |
  | History format (file `history.v<N>.sqlite3`) | 6 | 7 |
  | RoboPlan worker protocol | 13 | 14 |
  | Manager-liveness RPC (`manyforge.manager-liveness.request`, `.response`) | v2 | v3 |
  | Kernel cell-admission RPC (`MFCA`) | 2 | 3 |
  | Kernel Apply-fence RPC (`MFNKAFR`, physical / provider scopes) | 2 / 5 | 3 / 6 |
  | Selected-runtime composition RPC (`MFNSRC`) | 6 | 7 |
  | Native projection RPC (`MFNPRPC`) | 4 | 5 |
  | Digest domains `manyforge.host-io-source`, `manual_operation_admission`, `manual_program_handover` | v1 | v2 |
  | Manager Apply journal digest domains `component-manager-apply-intent`, `-apply-fence-attempt` | v2 | v3 |
  | Digest domain `cell-admission-claim-intent-digest` | 1.0 | 2.0 |
  | Execution runtime manifest (`manyforge.ros2_control_execution_runtime_manifest`) | v1 | v3 |

  Within these unreleased versions: an `MFCA` acquire and release end with a
  presence byte for the Manager-Apply facts (candidate bundle; Apply id,
  generation and outcome); every `MFNKAFR` channel request except Release ends
  with the Manager's current publication receipt; the Manager-liveness
  request carries the full publication receipt in place of its generation,
  graph and pointer digest. The Manager-liveness request, the retained
  `manager_liveness_policy` (runtime manifest v3) and the Program-runner
  liveness probe and acknowledgement no longer carry the Manager-loss
  local-safe contract id and revision; the Manager-liveness response (also
  inside `MFCA`) and the Program-runner acknowledgement no longer carry the
  receipt age or the receiver status digest, and the
  `manyforge.manager-liveness.status` digest is gone.

  New: `manyforge.application_processes.v1`, the list of processes the
  launcher hands the Manager (`current/application-processes.json`).
- **History is `history.v8.sqlite3`.** History is kept in a directory, one
  file per event format, `history.v<N>.sqlite3`; Headless takes
  `--historian-directory` instead of `--historian-database-path`. Only the
  current format's file is opened; an older file (`history.sqlite3` or a
  lower `v<N>`) is never opened, upgraded or shown, and the History panel's
  retention notes name it. An id filter (run, operation, node attempt or Stop
  number) accepts the number, its display form (`3f9a/op7`) or its full form
  (`<16 hex>/op7`). *Integrators:* export anything you need from an older
  History file with SQLite tools; ManyForge does not read it.
- **History filters by start.** Every History event belongs to one
  application start, and `application_start_id` is a filter of
  `GET /api/execution/history`, its export and the debug export: with a run,
  operation, node attempt, Stop or action span number it selects that start's
  events (an earlier start's too), and alone it selects all retained events of
  that start. A number without a named start means the current start (no
  longer refused with `start_identity_required`); a start other than the
  current one is no longer refused with `stale_application_start_id`. A
  display form (`3f9a/op7`) must carry the named start's prefix, or the
  current start's when none is named, else `historian_query_invalid` (400);
  two different starts in one query, or a malformed start, are refused as an
  invalid request (422). "Action span" now follows the same start. The run
  list (`GET /api/execution/history/discovery?kind=program_run_id`) lists one
  start's runs (`application_start_id`, default the current start) in number
  order, and `kind=application_start_id` lists the starts that have History
  events, newest first. The History panel has a Start filter (current start,
  then earlier starts). Each row of the History page and summary page
  (`manyforge.historian_page.v3`, `manyforge.historian_summary_page.v3`)
  carries `application_start_id`. The previous-session report
  (`manyforge.workbench_previous_session.v2`) carries the
  `application_start_id` of the start it describes (null with its unfinished
  operations when that start's journal could not be read); History files the
  report and the "previous session unclean" alarm events under that start, so
  an earlier start's operation shows its own events and the report about it,
  and the current start's operation with the same number shows neither. The
  filter `source_owner_epoch` is removed (refused as an unknown parameter,
  422 `invalid_request`); alarms no longer carry it as a correlation.
  *Integrators:* select one start's events with `application_start_id`
  instead of `source_owner_epoch`; the assistant tool `manyforge_debug_export`
  no longer offers `source_owner_epoch`.
- **Stored Program values are `persistent-keys.v4.json`.** The Program
  runner's register file is named by its format version,
  `persistent-keys.v<N>.json`, and the runner takes
  `--persistent-key-register-directory` instead of
  `--persistent-key-register-path`. Only the current format's file is opened
  or created; an older file (`persistent-keys.json` or a lower `v<N>`) is
  never opened, moved, rewritten or deleted. Without a current file the
  stored values start empty and the runner logs one line naming the older
  file. *Integrators:* a `persistent-keys.json` whose `schema_version` ends
  in `.v4` can be renamed to `persistent-keys.v4.json` before the next start
  to keep its values; otherwise they start empty.
- **Processes take `--application-start-id`.** Headless, the Program runner,
  Composer and the execution host require `--application-start-id <16 hex>`
  and refuse to start without it; `--owner-id` is gone. The Manager passes
  it. *Integrators:* start ManyForge only through a launcher or the Manager.
- **Three Stop levels: Stop, Stop all and Halt.** The name "Full Stop" is
  gone.
  - **Stop** stops the selected Program groups; a manual move in progress
    keeps moving and the Program tree keeps running; **Resume** releases each
    group.
  - **Stop all** stops every group and every manual operation; the tree keeps
    running; it works with no Program and a new manual move is allowed right
    after. The Program panel's **All groups** row does Stop all; its button
    is labelled **Stop**.
  - **Halt** is Stop all plus the Program frozen and new manual moves
    blocked until **Execute** or **Reset**. The **Halt** button sends Stop
    all at once, then asks whether to halt the Program. After Execute the
    group holds stay until Resume. With no Program run, Halt holds nothing.
  - A Stop is never refused. An invalid group, operation, component or
    resource Stop becomes Stop all; an invalid Halt stays a Halt.
  - A Stop that ends uncontained raises a Halt by itself; the robot's
    component shows **Stop not confirmed** (`stop_unconfirmed`, activity
    unknown, cell latched) until its controller reports it idle. The run
    becomes halted once nothing is stopping any more, also after such a Stop,
    and keeps the reason `program_run_stop_failed`; Execute is refused while
    the uncontained operation is still in the run. Reset ends the run once
    nothing of it is stopping any more, also when its own Stop fails again,
    and completes.
  - Every Stop goes from Headless straight to the execution Kernel, never
    through the Program runner.

  Renamed or removed:

  | Before | Now |
  | --- | --- |
  | `POST /api/execution/full-stop` | `POST /api/execution/stop-all` |
  | — | `POST /api/execution/halt` (new) |
  | `POST /api/program/runs/{id}/full-stop` | removed (use `POST /api/execution/halt`) |
  | `POST /api/program/runs/{id}/resume-full-stop` | `POST /api/program/runs/{id}/resume-halt` |
  | control kind `cell_full_stop` | `stop_all` |
  | — | control kind `halt` (new) |
  | control kind `program_full_stop` | removed |
  | control kinds `program_resume_full_stop`, `program_discard_full_stop` | `program_resume_halt`, `program_discard_halt` |
  | MCP `manyforge_kernel` action `full_stop` | `stop_all` (the assistant has no Halt) |
  | Program node `kernel.full_stop` | **Cell Stop**, `kernel.cell_stop`: stops every operation in the cell without holding the Program; fails with `stop_not_contained` when a robot's Stop was not contained |
  | run states `full_stopping`, `full_stopped` | `halting`, `halted` |
  | `resume_full_stop_allowed` | `resume_halt_allowed` |
  | `expected_selection_revision`, `selection_revision` | `expected_hold_revision`, `hold_revision` |
  | reason codes `program_full_stop_*` | `program_halt_*` |

  *Integrators:* use the new routes, kinds and names; a request with an old
  name is refused as unknown.
- **Stops are recorded as Stop events.** A Stop reply carries `event_id`,
  `requested`, `applied`, `widen_reason` (`none`, `unknown_target`,
  `malformed`, `key_conflict`, `stale_start`, `unreadable_kind`), `covered`,
  `hold_revision`, `stale_diagnostics` and `stale_total`. `stop_id`,
  `stop_generation`, `resolution_disposition`, `resolution_reason`,
  `joined_predecessor_stops`, `affected_operation_revisions` and Stop
  certificates are gone, and `expected_stop_generation` is gone from Stop
  targets. Operations carry `stop_event_id`; each participant carries a
  `stop` object (phase, attempt, mode, attribution, containing stage,
  escalated). A Stop event's status (`manyforge.execution_stop_status.v2`)
  has `state` `pending` or `complete` and `result` `stopped`,
  `stopped_escalated`, `some_failed` or `no_effect`. The operation journal's Stop rows are
  `stop_event_accepted` and `stop_event_completed` with payload
  `manyforge.stop_event.v1`; `manyforge.stop_acceptance_projection` and
  `manyforge.stop_terminal_projection` are removed. The History filter is
  `stop_event_id`. *Integrators:* read Stop outcomes by event id.
- **Error codes of the Stop levels.** Added: `manual_handover_program_halted`,
  `program_halt_release_stale`, `program_selection_manual_operation_active`,
  `stop_event_record_lost`, `stop_fence_degraded`,
  `stop_lane_index_exhausted`, `stop_not_contained`,
  `stop_stage_watchdog_expired` and `stop_unconfirmed`. Removed, because
  nothing produces them any more: `emergency_stop_reserve_invariant`,
  `full_stop_intent_invalid`, `io_rule_response_priority_stale`,
  `operation_journal_stop_projection_failed`,
  `operation_journal_stop_terminal_projection_capacity_exhausted`,
  `operation_journal_stop_terminal_projection_failed`,
  `operation_journal_stop_terminal_state_projection_failed`,
  `program_full_stop_invalid`, `program_full_stop_outcome_unknown`,
  `program_full_stop_reset_failed`, `program_full_stop_reset_stale`,
  `program_run_stop_fence_capacity_exhausted`,
  `program_run_stop_fence_identity_invalid`,
  `program_run_stop_fence_not_releasable`, `program_run_stop_fence_stale`,
  `resource_stop_fence_orphan_state_invalid`,
  `resource_stop_fence_scope_invalid`, `resource_stop_generation_stale`,
  `stop_acceptance_operation_revision_duplicate`,
  `stop_acceptance_operation_scope_mismatch`, `stop_acceptance_proof_invalid`,
  `stop_acceptance_result_missing`, `stop_acceptance_time_invalid`,
  `stop_certificate_changed`, `stop_certificate_id_invalid`,
  `stop_certificate_not_resident`, `stop_counter_exhausted`,
  `stop_deadline_overflow`, `stop_id_invalid`, `stop_ingress_not_normalized`,
  `stop_join_transaction_missing`, `stop_journal_projection_plan_conflict`,
  `stop_owner_generation_changed`, `stop_participant_plan_missing`,
  `stop_projection_state_invalid`, `stop_replay_result_missing`,
  `stop_scope_snapshot_invalid` and every `stop_terminal_*` code.
  *Integrators:* drop handling for the removed codes.
- **Error codes.** Added: `application_exited`, `controller_goal_id_invalid`,
  `execution_host_planned_stop_overrun`, `manager_liveness_packet_refused`,
  `manager_planned_stop_overrun`, `operation_id_invalid`,
  `operation_journal_start_invalid`, `packet_refused`,
  `participant_id_invalid`, `program_run_id_invalid`,
  `request_key_invalid`, `request_key_required`,
  `runtime_unit_launch_in_progress`, `session_selection_unavailable` and
  `start_identity_required`. Removed, because nothing produces them any
  more: `authoring_reconciliation_changes_unrelated_owner`,
  `authoring_reconciliation_evidence_mismatch`,
  `authoring_reconciliation_invalid`,
  `authoring_reconciliation_inventory_mismatch`,
  `authoring_reconciliation_manager_evidence_invalid`,
  `authoring_reconciliation_successor_invalid`,
  `captured_stop_scope_invalid`, `captured_stop_scope_not_canonical`,
  `cell_close_containment_uncertain`, `cell_close_operation_nonterminal`,
  `claim_owner_epoch_stale`, `component_process_stop_outcome_unknown`,
  `component_process_stop_owner_unavailable`,
  `component_process_stop_pending`,
  `component_process_stop_response_unavailable`,
  `component_process_stop_result_unavailable`,
  `composer_authoring_recovery_invalid`,
  `control_owner_replaced`, `control_receiver_replaced`,
  `control_sequence_rollover_busy`, `control_sequence_rollover_required`,
  `execution_host_restart_awaiting_components`,
  `execution_host_restart_settling`, `execution_target_owner_stale`,
  `manual_owner_reconciliation_not_exact`,
  `multiple_owner_role_reconciliation_unsupported`,
  `normalized_full_stop_intent_invalid`,
  `normalized_full_stop_intent_not_canonical`,
  `normalized_stop_intent_invalid`, `normalized_stop_intent_not_canonical`,
  `operation_journal_owner_epoch_stale`,
  `operator_alarm_attention_owner_incarnation_conflict`,
  `operator_alarm_attention_owner_incarnation_stale`,
  `owner_epoch_reconciliation_identity_invalid`,
  `owner_role_reconciliation_unsupported`,
  `program_cycle_reset_interrupted`, `program_reset_claim_not_current`,
  `program_runner_reconciliation_evidence_invalid`,
  `program_run_owner_stale`, `readiness_timeout`,
  `reconcile_authorization_not_exact`,
  `reconcile_current_owner_not_authorized`, `reconcile_evidence_not_exact`,
  `reconcile_inventory_not_exact`, `reconcile_parent_child_unsettled`,
  `reconcile_predecessor_unsettled`, `reconcile_replay_conflict`,
  `reconcile_shape_invalid`, `reconciliation_owner_reader_unavailable`,
  `recovery_footprint_owner_invalid`, `recovery_receipt_owner_invalid`,
  `recovery_receipt_reconcile_invalid`, `replacement_epoch_not_new`,
  `replacement_identity_invalid`, `requested_full_stop_selector_invalid`,
  `requested_full_stop_selector_not_canonical`,
  `requested_malformed_stop_selector_invalid`,
  `requested_malformed_stop_selector_not_canonical`,
  `requested_stop_selector_invalid`,
  `requested_stop_selector_not_canonical`, `request_id_missing`,
  `request_owner_epoch_stale`, `resource_orphan_mark_state_invalid`,
  `resource_orphan_reconciliation_generation_stale`,
  `resource_orphan_reconciliation_scope_noncanonical`,
  `resource_orphan_reconciliation_state_invalid`, `startup_failed` and
  `unreconciled_external_or_orphan_goal`. *Integrators:* drop handling for
  the removed codes.
- **Execution diagnostics v4.** `GET /api/execution/diagnostics` (and MCP
  `manyforge_kernel` `diagnostics`) now answers
  `manyforge.execution_status.v4`: it adds `runtime_collision_checks`, one
  row per robot with `controllable_component_id`, `check_period_ns`,
  `checks_run`, `checks_late` and `periods_skipped`. v3 is no longer sent.
  *Integrators:* accept v4.
- **The five launcher format ids are now version 2.**
  `manyforge.operator_launch_contract.v2`,
  `manyforge.native_operator_instance.v2`,
  `manyforge.operator_command_result.v2`, `manyforge.workbench_session.v2` and
  `manyforge.workbench_session_selection.v2` replace their version 1 ids
  because their contents changed in this cycle. Files and outputs with the
  version 1 ids are not accepted. *Integrators:* accept the version 2 ids.

### Added

- **The Deployment panel shows what the Manager is waiting on.** Under
  *Desired and active*, *Manager waiting on* lists each exchange with the
  execution host or the Program Runner that is still outstanding (for
  example *Execution host · status (management) · 12 s*). No wait has a time
  limit, so a stalled peer shows here; the row is absent while nothing is
  outstanding. Information only.
- **Move To orientation *Face down, source heading* (OD-301).** The TCP points
  straight down (base −Z) and turns about the vertical so its X axis follows
  the source's X axis seen from above: a part turned on the table is
  approached with the gripper turned the same way. *Face down* keeps one
  fixed heading.
- **Each Program Reset is a History row (OD-305).** The Program Runner
  records every Reset once at its end as `program_reset_finished`
  (component `manyforge.program_runner`): succeeded, refused, failed or
  unknown with its typed error, the options (*Reload initial scene*, *Reset
  robot position*), the run it reset, and, when the scene was reloaded, the
  Applied Program it used (program revision, applied record digest) and the
  logical-scene revision the verified readback left, for example *Program
  reset succeeded · reloaded initial scene (scene revision 10)*. New Headless
  route `POST /api/execution/history/program-reset-outcomes`. A lost History
  row never changes the Reset's result.

### Changed

- **Stop all and Halt are enabled only when there is something to stop
  (OD-300).** The **All groups** row's **Stop** is enabled while a manual
  move or Program motion can move; **Halt** also while a Program run is
  active. With nothing to stop both are disabled and say why; while the live
  status feed is not current both stay enabled. With no Program run, Halt no
  longer asks for confirmation: it is Stop all.

- **Add and rename initial-scene objects.** In the Scene editor, **Add object**
  (formerly *Add box*) asks for the object's name and shape (box, sphere,
  cylinder, or a mesh from the approved files). **Rename** renames the selected
  object and every reference to it — Program nodes, keys, contacts, viewer
  settings and the Deployment's pose-source links and contact inputs — as one
  Draft edit (`scene_draft_rename_object`); a name in use or not matching the
  Program rule is refused.

- **A slow execution host no longer halts motion; no Manager request to the
  host has a time limit (OD-290).** The host's launch (was 10 s for the exec
  and 10 s for its readiness), its periodic status, the Apply fence, cell
  admission, Host Apply (was the sum of the components' budgets), projection
  requests and the Manager's liveness reports (were 750 ms) now wait for the
  host's answer; the host's own replies wait for the Manager likewise. A wait
  ends early only when the host exits (`execution_host_exited`) or ManyForge
  stops (`application_stopping`). The Manager's loop never waits on the
  host: it reads each status answer at a later tick. A slow answer sends no
  Halt and no longer makes the host count as faulted (the cell stays ready).
  While one request waits, other requests to the host answer
  `execution_host_late` at once with `effect: none` (its text is now
  "Execution host reply outstanding"; details `exchange`, `waited_ms`,
  `effect`; `bound_ms` is gone), except that a request is sent behind an
  unanswered status and answered once the host replies.
  `execution_host_late_reply` is now an information line
  (`{"code":"execution_host_late_reply","exchange":…,"waited_ms":…}`, without
  `bound_ms` and `halt`) for a request still unanswered at the Manager's next
  tick, followed by `execution_host_late_reply_settled` when it is answered.
  The Halt with source `manager.execution_host_late` and its Composer text
  "Halted: the execution host was late." are gone. The host logs its
  start-up steps (`execution host start-up: …`). This replaces the late-host
  handling of the entries below.
- **An old component status report no longer closes the cell; a slow
  execution host no longer pauses the Program Runner's liveness (OD-295).**
  The Manager's 5 s limit on the age of a runtime unit's status report is
  gone: a unit converges on its first report and its identity checks, and an
  old report by itself makes nothing non-converged (Program start, the next
  node, manual moves and Apply are no longer refused for it). The Manager's
  liveness work now runs on two lanes: one renews the Program Runner on its
  heartbeat whatever the execution host does, the other renews the host's
  receivers and publishes liveness and cell readiness. Planned maintenance
  and Apply settlement post their request to the second lane and pick up its
  answer on the Apply's next step, which that lane requests when it is done;
  the Apply lane no longer waits on another lane (an Apply's admission close
  shows as a pending step, and a successful Apply's release may show as
  pending settlement for a moment). A newly started Program Runner is
  reconciled in a second renewal round, right after the host's receivers
  are. Each runtime unit's report age (`report_age_ns`, optional) is
  published in the Manager section's `runtime.observed_units` as information
  only.
- **A slow Program Runner no longer stops the run (OD-296).** The Manager's
  liveness exchange with the Program Runner has no time limit any more (was
  250 ms for the connection and 250 ms for the answer; the Runner's own
  receive limit of 200 ms is gone too). It ends on the Runner's answer, on the
  Runner refusing or closing the connection, or on ManyForge stopping; a slow
  Runner holds only the Manager's Runner lane. A Runner that is really gone
  still stops the run (`runner_loss` Stop), and the loss now carries the
  typed code `program_runner_contact_lost` (new) in the Runner-loss alarm's
  `fault_code`, which the operator panel shows as the cause; a Runner fault
  keeps its own code. An exchange still outstanding at the Manager's next
  status tick is published as information (below).
- **Commands to the Manager wait for their answer; the Manager's loop only
  ticks and supervises (OD-298).** Manager commands (scene commits, pose
  latches, Apply acceptance, every other command) and the periodic
  reconcile run on a command lane, in the same order as before; the main
  loop keeps the status tick, signals, supervision of the application's
  processes and the stop sequence. "Manager not answering" (status tick
  silent for 2 s) now means only that loop: a command held by a slow
  execution host no longer turns the Manager tile offline. The Headless
  API's command wait (was 5 s for the whole command) and the execution
  host's before-planning latch (was 5 s) now limit only the connection: a
  connected command waits for its answer, ended by the reply, by the
  Manager closing the connection (`manager_command_unavailable`, also for a
  connection closed without an answer, which was
  `manager_command_response_invalid`) or by shutdown. The Manager's own
  250 ms limits on reading a command and sending its answer are gone; those
  waits end when the client closes the connection or ManyForge stops.
  `shutdown_runtime` is answered after the stop sequence, as before. New
  optional field `runtime.outstanding_exchanges` in the Manager section (and
  so in the REST runtime snapshot and Manager status projection): each
  exchange the Manager is waiting for that was still outstanding at its
  previous status tick, as `{peer: execution_host | program_runner,
  channel, exchange, since_ns}` (`since_ns` on the clock of
  `observed_at_ns`); information only, nothing acts on it.
- **Scene editor orientation is roll, pitch and yaw.** An initial-scene object's
  orientation is always shown and edited as roll, pitch and yaw in degrees; an
  object stored as a quaternion is shown converted and saved as `rpy_deg` when
  edited (same orientation).

- **Projection preparation, process inspection and projection rebuild have
  no time limit (OD-270).** They wait for the execution host's answer
  instead of 10 s; the wait ends early only when the host exits (new code
  `execution_host_exited`; ManyForge stops the application) or ManyForge
  stops (new code `application_stopping`). While a process inspection or a
  rebuild runs, other requests to the host answer
  `runtime_unit_launch_in_progress` (phase `inspecting` or `rebuilding`) at
  once instead of waiting. The Manager logs each projection preparation's
  start and duration. A stop no longer waits behind such an exchange, and a
  second stop request again ends a host that does not stop.
- **A new Apply request no longer waits while an Apply step runs (OD-270).**
  It is refused `apply_busy` with `effect: none`; the replay of an accepted
  Apply is still answered.
- **Apply and Revert keep the live Scene and can reload the initial scene.**
  A Deployment Apply or Revert now keeps the live Scene like a Program Apply
  or Revert (the Composer sends `scene_initialization: "preserve"` instead of
  `"initialize"`); only Load and New initialize it. The Apply and Revert
  confirmations offer **Reload initial scene** (off by default): on every
  Deployment Apply and Revert, and on a Program Apply or Revert when the
  Program's initial scene changes. Once the Apply or Revert is Applied, one
  Reset with that option follows (objects back to their start poses,
  persistent keys to their initial values); its refusal or failure is shown
  as the Reset's own error and the Apply stays. Without it, the live cell
  keeps its current scene. A Deployment Apply that
  removes a component carrying an object fails as before
  (`configuration_preservation_failed`): reload the initial scene first, then
  apply. Objects placed relative to a moved component keep their old cell
  pose until a reload. Revert, like Apply, now Resets a finished, stopped or
  held run first ("Reset run and Revert", in the Program and Deployment
  confirmations). The Composer's Reset-and-Apply
  context (`POST /api/authoring/reset-apply-contexts`) takes an optional
  `action` (`apply`, the default, or `revert`).
- **The UR5 example Scenarios `mock_ur5_pick_and_place`,
  `mock_ur5_pick_and_place_minimal` and `mock_ur5_vision_pose_pick` use the
  UR5e with a Robotiq 2F-85** (`robotiq_2f_85` mounted on the arm's
  `flange`), like `mock_ur5_vision_bin_pick`, instead of RoboPlan's UR5 model
  with its box gripper. Their Programs close and open the Robotiq instead of
  setting a simulated `gripper_closed` value, and attach the part to its
  `tcp` (the mount, the UR5e `tool0`); the pick targets of
  `mock_ur5_pick_and_place` sit 0.14 m above the part so the open fingers
  straddle it. `mock_ur5_pick_and_place_minimal` loads again: its `table`
  now sits in the cell frame, in front of the arm, at the arm's base height.
- **A component fault raises the alarm "Component fault" (OD-247, OD-248).**
  Each component in fault (simulators excepted) now has one alarm,
  `manyforge.runtime.component_fault` (priority high), whose headline is the
  fault's own text. It is Resolved when the fault ends and stays listed until
  acknowledged, with its raised, returned and acknowledged rows in History; a
  changed fault code while the fault lasts resolves the earlier alarm and
  raises a new one. It gates nothing: the cell latch already blocks execution.
  While the cell is latched it is shown inside the latch item. The alarm
  catalogue is now version 2.13.0, so every alarm's condition id changes.
- **"Component stopped responding" clears by itself (OD-245).** The fault
  `component_owner_stalled` stayed until ManyForge was restarted, even when
  the component's internal task finished a moment later, and the component
  offered Recover, which was refused. The fault now lasts only while the task
  has not finished and clears by itself when it does; the cell then runs
  again once every component is healthy and idle, as after any fault. No
  action is offered while it lasts, and its text says to restart ManyForge if
  it does not clear. The log keeps the line written when the stall is
  detected and adds one when it ends.
- **"Component did not stop in time" has its own code (OD-246).** When a part
  of a component does not finish stopping within its time limit (while an
  Apply replaces the component, at shutdown, or when a robot's controller
  binding is replaced, as at Prepare or Reset position), the refusal and the log
  now carry `component_quiesce_not_drained` instead of
  `component_owner_stalled`, which now means only the "Component stopped
  responding" fault.
- **The Manager refuses a run folder that holds a previous run with a typed
  start-up error, before it starts any process (OD-242).** It writes
  `manager_run_folder_holds_previous_run` as its JSON start-up error and
  exits with status 70, as for its other typed start-up refusals; before, it
  wrote a plain message, and Headless, the Program runner and Composer had
  already been started.
- **The assistant's MCP interface refuses a request holding NaN or Infinity
  (OD-232).** The MCP library turned such a number, or one too large to hold
  (such as `1e999`), into an empty value, so ManyForge carried out a request
  the sender had not written. Every tool call other than a Stop that holds
  one is now refused before anything is carried out, with the answer a
  repeated member already gets (HTTP 400, JSON-RPC `-32600`). A Stop is sent
  on as the widest Stop: a `manyforge_kernel` `stop` or `stop_all` with one in
  its body is sent with an empty body, a `manyforge_cycle_control` Stop
  command with one in its payload with an empty payload; both become Stop
  all (a Halt stays a Halt).
- **Stopping the application waits for each step instead of a time limit
  (OD-187).** The Halt is waited for until it is complete (no longer 3 s),
  each of Composer, the Program runner and Headless until it exits (no
  longer killed after 5 s), and the execution host until it exits (it no
  longer ends itself after 10 s). The log shows each step as it starts and
  ends (`application stop: waiting at <step>: …`), and the execution host's
  Halt is shown as its `planned-halt` phase, so the false
  `shutdown stuck … to force: manyforge-operator stop` line during a normal
  Halt is gone. Each `manyforge-operator stop` now sends one SIGTERM to the
  Manager and waits until the application has ended. A second stop request
  (a second `stop`, Ctrl+C or SIGTERM to the operator launcher, or a second
  SIGTERM to the development workbench) ends the processes still running, with `application_stop_forced` and one
  `application_process_killed` line per process; the Manager still writes
  its own records. Driver processes keep their 10 s grace, and the
  container's stop limit stays the outer end.
- **A stop that did not complete is no longer reported as normal
  (OD-187).** When a process was ended by force, the execution host's exit
  was not clean or the Halt did not complete, the Manager ends with status
  74: the operator launcher ends with the new code
  `application_stop_incomplete` (exit status 73), the session's shutdown is
  recorded as unknown, and the next start reports that the shutdown was
  unclean or could not be verified.
- **The development workbench asks the Manager to stop before it stops the
  frontend server**, so the Halt is no longer delayed by up to 10 s.
- **A run end the launcher cannot write has its own code (OD-229).** When
  the operator launcher cannot write the end of a run into the run folder
  (full or failing disk), `start` now ends with `run_end_not_recorded` and
  exit status 71 instead of `operator_configuration_invalid` and 64. The
  next start treats that run as ended uncleanly, as before.
- **The execution host logs how many operation journal records it still has
  to write when its shutdown drain starts** (`manyforge_journal_drain
  queued=N`), before anything outside can end it.
- **Component group actions and Apply steps wait for the component's own
  result (OD-214).** Enable all, Prepare all and the other group actions,
  Recover and enable of several components, and the Disable and Prepare steps
  of a Deployment Apply, Load or New no longer end `unknown` ("didn't finish
  within N s") when the component's lifecycle command time limit passes. Each
  waits for the action's result, which the component itself ends within that
  limit, or for a Stop. A component that reports `component_owner_stalled`
  ends its step at once, `unknown` with that code.
- **A Real xArm Enable no longer waits for a Stop when the controller manager
  doesn't answer (OD-214).** The hardware switch at Enable, and the joint
  state broadcaster switch that follows it, are bounded by the arm's lifecycle
  command time limit: an unanswered one ends the Enable `unknown`.
- **Move until signal and Probe search can take over a moving robot
  (OD-223).** A motion sent to a robot that is still running an earlier
  Program motion is no longer refused when either motion is a Move until
  signal or a Probe search. The running motion's rule keeps watching until the
  robot switches to the new motion, and the new motion's rule watches from the
  moment the new motion is sent. The error `scoped_motion_takeover_unsupported`
  is removed.
- **A Move until signal or Probe search stopped before its rule watches
  reports the real reason (OD-241).** When such a move is stopped or halted
  before it starts, it is handled as any stopped move, with that Stop's
  reason. When its signal is already on at the start, the node fails with
  "Interrupt signal already active" (`motion_interrupt_source_active_at_arm`).
  Before, both ended as "Interrupt result missing"
  (`motion_interrupt_result_missing`), which now remains only for a move that
  ran to its end without a rule result, or a result that does not add up.
- **Less work while a Stop may be waiting (OD-221).** When a component Enable,
  an Apply or the release of a retired engine adds or removes a robot's
  control worker, the threads are started before, and joined after, the
  Kernel's state lock that a Stop needs. The record of an AI-model attempt is
  written to History after the API's core lock is released; a call that races
  shutdown may now be refused with `historian_closed` instead of
  `headless_api_closed`. Diagnostic lines on the motion, replacement and Stop
  paths (for example `manyforge_goal_feedback_first`,
  `manyforge_moving_scale_hold`, `manyforge_loss_cancel`) are printed after
  their locks are released; their text is unchanged.
- **Simulated Mock inputs are delivered like a device's readings (OD-224).**
  A timed change of a node's simulated input and a Mock output's echo are
  recorded a moment after they are made, as a device's reading is; the change
  keeps the time it was made. A node that starts several simulated inputs sets
  them one after the other: a wait on them that begins in that instant, in a
  parallel branch, may see some already set; the node itself still reads all
  its start values at once. These steps no longer hold up the cell's other I/O
  devices. The same applies to the machine I/O banks of an Isaac cell, which
  use Mock I/O.
- **Late Program ticks are counted and logged (OD-213).** A tick of a run
  that ends after its period (10 ms by default) is counted; nothing is stopped
  for it. Each run of consecutive late ticks writes one
  `manyforge_fault code=program_ticks_late` line when it ends (and one every
  1000 late ticks while it lasts) with the count, the longest tick and the
  run's totals; a run writes at most 64 such lines. The work at the end of a
  run (its end with the cell latch, rules back to their start state, the
  ended state in the cycle journal) no longer runs on the thread that starts
  the ticks, so other runs' ticks are not delayed by it.
- **A Program's motions and commands start about 70 ms sooner (OD-234).** The
  execution host reads and verifies the Program and its Program Binding once,
  when it takes on the run, and every start of that run, and every operation
  query of its control nodes, uses that copy (before: it read both files from
  disk and verified them again for every motion, gripper command and query).
  A Program or Binding file altered on disk in the middle of a run is
  therefore no longer noticed at the next motion, only when the next run is
  taken on.
- **A motion starts about 15 ms sooner again (OD-235).** The motion engine
  takes the two Stop plans the Kernel built for the start as they are, instead
  of building both again to compare them; it still checks that each plan
  belongs to this operation and participant. A take-over, whose preparation
  was kept since it was accepted, still has its plans checked before it is
  prepared.
- **The Program runner's full memory clean-up runs at start-up, Load and
  Reset instead of in the middle of a run (OD-234).** After each of these,
  and without a clean-up when a run starts (once its tree is built), it sets
  the long-lived objects aside, so the automatic full clean-up during a run
  no longer scans them; it stopped the whole runner, ticks included, for
  about 150 ms (max 215 ms). Load and Reset answer that much later. When
  automatic full clean-ups still ran since the previous of these points, the
  point writes one `program_runner_heap_settled` warning with their count and
  the longest, the point, the objects set aside and its own pause.
- **A slow output write no longer holds up other requests to the execution
  host.** Output writes (manual and Program) wait for the device on a lane of
  their own, one at a time in arrival order, as before; the Kernel admits each
  one when it starts, not when it arrives. With eight writes already waiting,
  the next is refused with `execution_io_output_lane_busy` (before: it waited).
- **Scene nodes, Set output, a pneumatic gripper's valve writes and Set TCP
  no longer hold up the Program tick (OD-213).** Each node sends its request
  off the tick, one at a time per run in order, and stays running until the
  answer, which it returns on a later tick (about one tick later; a node in
  parallel that reads the Active TCP during Set TCP reads the previous one).
  These are atomic: a Stop that holds the node, or a Halt, before the request
  was sent keeps it unsent until the node runs again; once sent it completes
  and the node returns its real result, never `interrupted`, and the Halt, or
  the end of the run on Reset, waits for that answer.
- **Running motion, gripper and Kernel control nodes no longer ask the
  execution host for their operation's state every tick (OD-213).** The host
  pushes every resident operation's state on its event stream, and the nodes
  read that copy; a node sees its operation end at the first tick after the
  stream delivers it (at most one tick later than before, plus the stream's
  own delay), and a Halt stops a running motion without asking first. While the stream is down the nodes stay
  running until it is back (it is lost only when the host ends, or after a
  runner that takes nothing for 3 s). *Formats:* the event stream is
  `manyforge.execution_event_stream.v4`; its `state.operations` gains
  `resident` (at most 64 resident operations, lowest ids first, each with the
  `read` reply's `operation` without the participants' `progress` and the
  `updated_at_ns`, `control_pending` and `last_control`; `operation` is null
  above 16 KiB) and `resident_total`. The execution command replies are
  `manyforge.execution_command_response.v6`: the `submit`, `reset` and
  `acknowledge_completed` acceptances gain `operations_change`, the table's
  counter after the acceptance.
- **A Program command that meets another one in progress is refused at once
  (OD-144).** The Program runner carries out one command at a time. Until
  now a second command waited for the first and, after 30 s, was reported
  "Program runner not available" but still carried out later. Now it is
  refused at once with `execution_control_ingress_busy`, whose details name
  the command in progress (`command_in_progress`), and it is never carried
  out later; the same command sent again while it runs is answered
  `execution_control_command_in_progress`. The command in progress is
  published in the Program cycle status (`runner_commands.in_progress`, see
  the next entry). Every panel disables Execute, Reset, Run/Resume,
  Retry/Continue, value writes and stored-value edits meanwhile, with the
  reason "Not available while another Program command is running."; Stop,
  Stop all and Halt never pass through the runner and stay available. The
  automatic scene load after an Apply retries a busy runner within its 30 s,
  as it does while the runner is not ready. *Integrators:* treat
  `execution_control_ingress_busy` as "nothing was done; send again when
  `runner_commands.in_progress` is null".
- **Program commands are answered when they are accepted, and the cycle
  status shows each command's step and how it ended (OD-214).** Execute,
  a group's Run and Resume, the handover before manual moves, Execute after
  Halt, recovery actions and manual results, Program-value writes,
  stored-value edits and Reset are answered as soon as the Program runner has
  recorded them, with `manyforge.program_command_reply.v1`
  (`{schema_version, command}`); before, they were answered only when done.
  This reply replaces `manyforge.program_runtime_control_result.v2`,
  `manyforge.cycle_recovery_result.v3`,
  `manyforge.program_cycle_reset_result.v1`,
  `manyforge.persistent_key_edit.v2` and the run returned by Execute,
  Run/Resume, the handover and Execute after Halt; the run, the controls,
  the recovery offer and the stored values are read from the status as
  before. A refusal is answered at once with its code, as before. The
  Program cycle status replaces `command_in_progress` with
  `runner_commands`: the command holding the runner and the last 8 that
  ended, each with its kind, request key, step (for example `admitting`,
  `claiming`, `applying`, or Reset's phase), acceptance time and end
  (`succeeded`, `refused`, `failed` or `unknown`, with its error code); the
  control-state stream is `manyforge.program_control_state.v4`. A request
  sent again with the same key gets its command's row back and is not carried
  out twice. A refusal given at once because another command is in progress
  is not a row. Scene preparation after an Apply still answers when done.
  *Integrators:* read a command's outcome from its row
  (`runner_commands`, by request key), not from the reply.
- **The Composer shows a running command's step and, when it does not
  succeed, its reason (OD-214).** While a Program command runs, the reason
  on the buttons it holds back names the command and its step (for example
  "Execute, claiming the cell"); an Apply, Revert, Load or New names its step
  the same way. When a command you sent ends other than succeeded, the
  error-catalogue text of its code is shown where its refusal was shown
  before. The Composer no longer gives up on a command's reply after 5 s and
  shows "Command delivery is unconfirmed" only when the reply is lost. For
  the commands it sends over HTTP (Execute, Run, Resume, Execute after Halt,
  recovery actions, manual moves, Apply, Revert, Load, New and stored-value
  edits), sending the same command again after a lost reply reuses its
  request key, so the owner answers with that command's row and does not
  carry it out twice. Commands sent on the control WebSocket (Reset,
  Program-value writes, manual results) are named by the control session and
  their place in that session, so an answer is kept only within one session:
  after a reconnect, sending such a command again is a new command.
- **Plan pick sequence and Plan place sequence no longer hold up the
  Program tick (OD-213).** The node asks the execution host to plan and is
  RUNNING while it plans; its parallel siblings keep running. It follows its
  plan on the host's event stream and reads the result once, when it is
  ready. The failure after 30 s with no answer is gone. A Halt, a Stop that
  holds the node, the end of its branch and Forced Program End cancel this
  plan only (the node reports `interrupted`); after Execute or Run the node
  plans again from the start. A Stop no longer cancels the plans of other
  robots, and a planning failure reaches the node with the host's own code
  (for example `pick_planning_cancelled` after a Reset).
- **Pick and place planning is a job that is answered at once (OD-213).**
  `POST /api/execution/pick-place/plans/pick` and `…/plans/place` answer as
  soon as the plan is accepted, with `planning_job` (`job_id` = the request's
  `sequence_id`, `state` `accepted`), instead of waiting for the result. The
  job is read with `GET /api/execution/pick-place/plans/{job_id}`; its
  `state` is `accepted`, `planning`, `done` (with `planning_result`, as the
  plan reply carried before), `failed` (with the typed `error`) or
  `cancelled`. `POST …/plans/{job_id}/cancel` cancels this plan only, and
  `POST …/plans/{job_id}/release` drops a finished job; the host keeps at
  most eight jobs (`execution_planning_jobs_busy` beyond that,
  `planning_job_exists` for a name still held, `planning_job_unfinished` for
  a release before the end) and drops a Program run's jobs at its Program
  Reset. A Stop no longer cancels plans; a Reset still does.
  *Integrators:* read the job until `done`, `failed` or `cancelled`, then
  release it.
- **ManyForge keeps its own files within disk limits and does not start on a
  nearly full disk, in both launchers.** At each start, before anything is
  written, the launcher prunes previous runs and older History files (five
  runs, 2 GiB) and, while ManyForge's files take more than 10 % of the disk or
  less than 10 GB is free, deletes more of them, oldest first; the newest
  run, the reported run and the current files are never deleted. While
  running, it repeats this every 60 seconds, only when a limit is exceeded.
  Each deletion is one log line. Below 10 GB free (or with no free inodes) on
  the disk that holds the records, `start` is refused with
  `disk_space_below_floor`, naming the disk and how much to free, instead of
  failing later with the system's "No space left on device". The limits are
  built in and can be changed in the site settings file, now
  `manyforge.site.v2`, by three optional members: `disk_max_percent` (default
  10), `disk_always_free_bytes` (default 10000000000) and
  `disk_machine_minimum_bytes` (default 0, not determined yet; it is added to
  the free space a start needs). `manyforge.site.v1` files are still accepted
  and use the defaults; a file with a disk member must say
  `manyforge.site.v2`. `manyforge-operator start` has a new optional
  `--site-settings PATH` (standard profile), read only for these limits.
  The Headless API accepts `--disk-free-floor-bytes` and
  `--disk-free-margin-bytes`, which both launchers pass.
  *Developers:* `MANYFORGE_LOG_EVIDENCE_MAX_DISK_PERCENT` and
  `MANYFORGE_LOG_EVIDENCE_MIN_FREE_BYTES` are removed; put their values in the
  site settings file as `disk_max_percent` and `disk_always_free_bytes`.
  `start` refuses to run while either variable is set.
- **Collision checks: one thread per robot, and a stop when they do not run.**
  Each moving robot's collision checks now run on a thread of their own, so
  one robot's checks cannot delay another's. A run of late checks writes one
  log line. If no check has verified a recent robot position within two check
  periods, the robot's own motion worker stops it: with the alarm "Collision
  checks stopped" (`runtime_monitor_checks_stopped`) when the checks did not
  run, or with "Robot position feedback lost" when the checks ran but the
  position was old. Both need Recover.
- **Operation stops while the disk cannot keep ManyForge's records.** The
  Headless API checks, on a thread of its own, the free space (and free
  inodes) on the disks that hold the records once a second, and the Kernel
  journal's and History's queues. When free space falls below the floor, or
  either queue is full, it sends one Halt (the run status shows "Halted: the
  disk cannot keep ManyForge's records.") and raises the alarm
  `manyforge.runtime.disk_cannot_keep_records` (priority high, no
  acknowledgement). While it is active, Run, Resume, Program motion,
  take-over and retry are refused as for any alarm interlock, and manual
  moves and a Reset's move back to the start position are refused too
  (`manual_move_disk_cannot_keep_records`,
  `reset_position_disk_cannot_keep_records`); Stop, Execute after Halt,
  Reset without the move back, Apply, Load, New, component actions, Save and
  History stay available. A Reset that asks for the move back is refused
  before it starts (`program_cycle_reset_position_unavailable` with that
  reason), and the Reset dialog shows the reason at the move-back option.
  The alarm clears by itself once free space is back
  at the floor plus 1 GB and both queues have been written empty; nothing
  moves by itself (press Execute, then Resume or Run). A single record that
  cannot be written still only drops and counts it. The alarm catalogue is
  2.12.0; the "Operation records are being lost" and "History is missing
  records" alarms no longer say "Motion is not affected.". *Formats:* the
  event stream's (`manyforge.execution_event_stream.v4`) and the `events`
  reply's `runtime_faults.operation_journal_write_fault` gains `queue_full`;
  the motion-attention projection
  (`manyforge.operator_alarm_motion_attention.v4`) gains
  `disk_cannot_keep_records`.
- **Operation alarms and panel updates come from the Kernel's memory, not
  from the journal file.** The execution host's event stream is now format
  `manyforge.execution_event_stream.v4`: its `state` message carries
  `operations` (a change counter and the operations currently in a fault
  state, with the facts their alarms show), and each round sends `state`
  before the journal rows. The motion-fault, collision and lost-feedback
  alarms are raised and cleared from that table: a slow or stalled journal
  disk no longer delays or loses them. Journal rows remain History records.
  An alarm now also clears when the operator's Recover or Retry closes its
  operation (before, it stayed until the end of the start). A manual move
  that fails before it is sent shows no alarm, only its refusal and its
  History entry. A fault that starts and ends between two stream messages
  is in History but not shown as an alarm. An alarm's error message is cut
  at 256 bytes and ends in "…"; History keeps the whole text. If more than
  32 operations are faulted at once, or an identity is longer than 128
  bytes, the operation alarm source reads as not fully reconciled.
  *Integrators:* stream clients must accept v3 (the `events` command reply
  is unchanged).
- **Recover starts a component's exited process again, for every kind.**
  When the process behind a component ends by itself, Prepare or Recover
  starts it again, as they already did for an xArm: Mock and Isaac robots
  and grippers (their launch) and I/O devices (simulated PLC, pose source,
  AI model). The component then waits for the new process within its
  lifecycle command time and ends prepared; nothing is enabled and nothing
  moves. The fault of an exited I/O device now offers Recover, so "Recover
  and enable" works for it too. A failed restart fails the action with
  `component_driver_restart_failed`; the fault stays and the operator can
  try again. No Load is needed any more.
- **A failed ROS connection inside ManyForge has its own fault code.** A
  component whose in-host ROS transport failed now shows
  `fault_ros_transport_failed` ("ROS connection failed") instead of
  `fault_process_exited`; Recover rebuilds it, as before. *Integrators:*
  handle the new fault code where you matched `fault_process_exited`.
- **The execution host reads neither the Manager's Apply journal nor, after
  start-up, its publication store.** It acts on what the Manager's requests
  carry: an Apply's claim release states whether that Apply succeeded, its
  claim acquire names the candidate bundle, and liveness and fence requests
  carry the current publication. The host learns that an Apply succeeded when
  that release arrives: until then the Program-value context answers
  `bb_source_not_ready` and the empty-cell global rules wait. Refusals and
  stalls caused by reading those files are gone.
- **Shutdown stops the cell first.** Every end of the application (a stop
  command, a stop signal or a process exit) runs one sequence: the Manager
  asks the Kernel for a Halt and waits up to 3 s for it to settle, then
  stops Composer, the Program runner and Headless in that order (each
  SIGTERM, up to 5 s, then SIGKILL), then shuts the execution host down, whose
  first step is again a Halt with up to 3 s to settle. A Stop that
  cannot be made or does not settle in time is logged and shutdown
  continues. The workbench's `docker stop` allows 30 s (was 15 s).
- **Headless never refuses a Stop as busy.** Stops wait only behind other
  Stops (two at a time) and are never answered
  `execution_control_ingress_busy`; ordinary commands keep their busy answer.
- **A Stop partly under running Stops stops only what is not stopping yet.**
  It gets its own Stop event; robots already stopping are covered without
  restarting their Stop, and the event completes when everything it covers
  has stopped. A repeated Stop (same request key, same content) returns the
  first answer. Before, an overlapping Stop was widened to a stop of the
  whole cell (`overlapping_stop_transactions`).
- **The execution host is no longer stopped when it answers the Manager
  late.** The late request answers `execution_host_late` (outcome unknown),
  further requests to the host answer the same at once, and the Manager logs
  `execution_host_late_reply` once and sends one Halt. The host counts as
  faulted only while its reply is outstanding and stops counting when the
  reply arrives; the Halt stays until Execute or Reset. Before, the host was
  stopped, which ended the application. New error code:
  `execution_host_late`.
- **The application no longer ends by itself when the Manager's management
  channel to a running execution host fails.** The host is handled as a late
  host that never answers: requests answer `execution_host_late`, the Manager
  logs `execution_host_late_reply` once and sends one Halt, and the host counts
  as faulted until the operator stops ManyForge and starts it again. Before,
  the Manager stopped the host, which ended the application. A host that has
  exited still ends the application.
- **A malformed Manager liveness message no longer ends the execution
  host.** The host refuses it, logs `Manager liveness packet refused: …`, and
  latches the Kernel's internal fault (`manager_liveness_packet_refused`),
  which stops the cell and blocks motion until the application is started
  again.
- **A request that meets the execution host still launching or preparing is
  answered at once** with `runtime_unit_launch_in_progress` (HTTP 503)
  instead of waiting; retry it.
- **The operation journal names its start once** and stores operation and
  Stop event numbers as integers and request keys as 16 bytes.
- **Execution actions no longer wait for the operation journal.** Every
  action takes effect in memory; one writer thread writes its records
  afterwards, in the order of the actions, with SQLite `synchronous=NORMAL`.
  A failed write no longer refuses or undoes an action; the record is counted
  as not written. A row's `occurred_at_wall` is the
  time of its action, not of the write. Rows reach the event stream and
  History once written. A robot's Active TCP change (Set TCP, the TCP step at
  a motion's start, Reset) goes through the same writer, so a slow disk no
  longer delays motion starts on that robot and History shows the change
  after the rows of earlier actions.
- **The alarm `manyforge.runtime.operation_journal_write_fault` is now
  "Operation records are being lost"** (low priority, no acknowledgement):
  raised while the execution host drops records (full queue or failed
  write), cleared by itself once the journal writes again, never blocks
  motion; the journal marks such a start in `journal_metadata.records_lost`.
- **Cell-admission claims are two journal rows,** `cell_claim_acquired` and
  `cell_claim_released`; the four claim tables are gone. A claim takes effect
  in memory and is never refused or left held by a journal write, so
  `persistence_outcome_unknown` is removed. The previous-run report counts a
  claim acquired without a release as unresolved.
- **The previous-run report lists unfinished operations.** The next start's
  report on the previous run (`manyforge.workbench_previous_session.v2`)
  lists up to 64 unfinished operation numbers of the previous run, each
  marked `host_replaced`, and their count.

- **The execution Kernel answers every Program Stop.** A group Stop, Stop all
  or Halt goes from Headless to the Kernel and never through the Program
  runner, which learns of it from the Kernel's state. The Kernel never
  refuses it:
  - A repeated Stop with the same request key and content returns the first
    answer; the same key with different content becomes Stop all (a Halt
    stays a Halt; `widen_reason: key_conflict`).
  - A group Stop naming a run that ended in this application start has no
    effect; one naming a run number higher than any run started becomes
    Stop all (`unknown_target`).
  - A group Stop whose path and body name different runs is Stop all
    instead of `program_run_path_invalid`.
- **Composer keeps its control connection open instead of closing it on a
  fault, so Stop keeps working.** Each case is recorded so its cause can be
  found:
  - A WebSocket command whose delivery the owner did not confirm within 1 s
    no longer closes the connection. Commands other than Stop stay disabled
    until the owner's watermark reaches it; the `command_delivery_unconfirmed`
    incident now names the command kind and sequence
    (`command_watermark_missing:<kind>:<sequence>`) and is resolved when the
    watermark arrives.
  - A Run, start or recovery command whose HTTP outcome is unknown (server
    error, network error or timeout) no longer closes the connection.
    Commands other than Stop stay disabled until the owner state shows a
    newer control revision or cycle generation; the incident names the kind
    and outcome (`http_response_unconfirmed:<kind>:http_<status>|network|timeout`).
  - An invalid control message while a Stop could still matter (a Program
    cycle starting, running, stopping, resetting or needing recovery; a run
    held, halted or halting; an unfinished manual operation) no longer closes
    the connection: Composer shows "Control state is invalid; commands other
    than Stop are disabled. Reconnect when motion has stopped.", stops
    applying owner state and still sends Stop. With nothing active it
    reconnects as before. Either way it is recorded as the new client
    incident `control_projection_invalid`
    (`parse_error|non_monotonic|invalid_projection:<message kind>:<sequence>`),
    resolved once a later session applies valid state.
  - These latches on an open connection are titled "Control commands
    unavailable" (with Reconnect); "Control connection unavailable" stays
    for a connection that is down.
  - A control connection that stays stale is replaced after 30 s, and only
    while no run or operation is active (recorded as `control_disconnected`,
    `control_stale_reconnect`).
  - The Composer backend relay waits up to 30 s (was 0.25 s) for the browser
    to take a frame. A send slower than 0.25 s, or one that times out, is
    logged at a bounded rate with the control session id, message kind and
    wait time.
- **A group Stop while the Program run is already stopping or halting is
  accepted instead of being refused.** It was answered with
  `program_motion_stop_invalid` ("motion Stop requires a current running
  Program"); now the Kernel accepts it like any Stop, and what is already
  stopping is not restarted.
- **Composer never refuses a Stop.** Group Stop, Halt and Stop operation are
  available whenever there is a run or an operation to stop. Nothing else in
  progress disables them: not a starting Execute, another pending command
  (such as an unconfirmed speed change), an earlier Stop or Reset still
  pending, a runner projection not yet loaded, or a control connection that
  is delayed, stale or synchronizing. A group Stop stays unavailable only for
  a group that is already held (or not started), also while a Stop or Halt
  ends the run; the **All groups** row's Stop (Stop all) and Halt are always
  available, also with no Program loaded. A repeated press sends
  another Stop, which covers what is still stopping without restarting it or
  has no effect; the button keeps its Stopping/Halting label. A Stop is sent
  whenever the control WebSocket is open, also while the heartbeat is late
  or after an earlier command's delivery was unconfirmed; other commands keep
  their gates, and the connection and control-state notices (delayed,
  stale, synchronizing, unavailable, delivery unconfirmed) now say
  "commands other than Stop are disabled". An `operation_stop`, `stop_all` or `halt` is sent without
  `expected_execution_owner_epoch` when Composer does not know the owner
  epoch. Robot Control keeps an active operation's panel, and its Stop,
  while the connection is not current.
- **Halt sends Stop all at once and asks only about halting the Program.**
  With *Confirm before halting the Program* on (the default), Halt sends Stop
  all without waiting and opens the confirmation at once; a refused Stop all
  does not cancel the Halt, and the confirmation says "Stop all not
  confirmed". It says "Motion is stopped." only once all motion has stopped,
  and shows "Waiting for all motion groups to stop…" until then. *Halt
  Program* is always clickable and sends the Halt; Cancel leaves every group
  stopped, ready for Resume. With that setting off, Halt sends Stop all, then
  the Halt, at once.
- **The Manager no longer holds leases on the Program Runner and the
  Kernel.** The Manager still reports its identity, the Runner's cycle status
  and cell readiness every 250 ms, but a report never expires. A Manager or
  Program Runner that is late or stalled (1 s, 10 s or longer) no longer
  stops the cell, inhibits motion, stops the running Program or makes the
  execution host exit with code 70. Motion already admitted stays under Kernel
  supervision. A failed report closes cell readiness (no Stop) and the next
  successful one reopens it. A Program Runner that stops answering during an
  active Program cycle still raises `program_runner_loss`, and the Kernel now
  stops that Program run's motion each time a loss begins (a program-run Stop
  with source `kernel.program_runner_loss` and reason `program_runner_loss`;
  not Stop all, nothing else in the cell is stopped; the run stays frozen
  until Execute or Reset). The loss is no longer kept for the whole
  application start: the "Program Runner lost during a run" alarm clears by
  itself when the Runner answers again, and its text no longer asks for a
  restart. Before, the expiring lease stopped the whole cell.
  Removed with it:
  - the Runner's 1 s expiry, its Manager-loss Stop (`manager_presence_expired`),
    its durable Manager-loss record and the `/api/program/liveness/status`
    route; a new Manager epoch is accepted and reconciled directly instead of
    waiting for the old one to expire;
  - the Kernel receiver's expiry timer and its scheduler thread, the
    `manager_epoch_expired` rejection, the Manager's retry gate, the host's
    wait for that expiry on a closed Manager channel, and the refusal of
    heartbeats after a stuck drain (`drain_stuck` still prints and waits);
  - the development workbench's wait for the Runner to see the Manager
    expire on shutdown.

  Formats: the retained `manager_liveness_policy` drops
  `expiry_timeout_ns` (runtime manifest
  `manyforge.ros2_control_execution_runtime_manifest.v2`), the private
  Manager-to-host liveness packets move to `v2`, and the Program-cycle journal
  moves to schema 10. Bundles and journals of earlier versions are refused.
  Error codes no longer produced and removed from the catalog:
  `manager_epoch_expired`, `manager_presence_expired`, `receiver_destroyed`,
  `watchdog_schedule_failed`.
- **Bounded work on the time-critical paths.** The request replay ledgers,
  Program-run fences and operation history are indexed by id in slots
  allocated once, so a Stop finds, adds and evicts entries without scanning or
  moving them and without new allocations. The global I/O rule projection
  queue is a fixed ring; scheduler lanes pick the next task without a scan;
  the gripper late-cancel prune no longer runs under the gripper authority a
  Stop takes; repeated Stop-path collision facts are recorded once. The
  runtime-scale replay ledger is now capped at the request replay capacity:
  the oldest entry is evicted, and a repeat of an evicted request id counts as
  a new request. An I/O signal's `ingress_depth` above 1024 is refused at
  Apply (`io_signal_configuration_invalid`), and Composer accepts at most 1024.
- **Speed changes no longer wait for planning, Submit or the disk.** The
  execution host runs speed changes on their own lane (thread
  `mf_scale_lane`), fed from both its sockets; the Headless sends them on the
  control socket beside Stop. The new value reaches every arm before the
  reply, and so does the moving operation's own speed step (its new speed
  generation); when that operation is busy with another change at that
  moment, the step runs at the next status poll, about 5 ms later, and if
  several values arrive meanwhile only the latest is recorded. The step never
  waits for the disk: its `runtime_scale_accepted` record is written
  afterwards, in the order of the actions, and a record that cannot be written
  is counted and raises the journal alarm while the status still advances. The
  reply no longer names the active operation (`active_operation_id`,
  `active_operation_revision`, `active_operation_scale_generation` are
  `null`); the runtime-scale status and an exact replay still show them. An
  operation's per-operation scale status stays `pending` until the next status
  poll. With eight speed changes already waiting, the next is refused with
  `execution_runtime_scale_lane_busy` (before: `execution_submission_lane_busy`).
- **Stops no longer wait behind component actions, the component model or
  alarm attention.** The execution host serves component actions (also
  Recover and enable), their recovery preflight, the component model and the
  operator-alarm attention heartbeat on a new socket,
  `execution-component.sock` in its run root, with its own thread. The control
  socket keeps every Stop form, the Stop status, carried-object-lost and speed
  changes, and refuses the moved commands with
  `execution_control_command_unsupported`; the new socket refuses every other
  command with `execution_component_command_unsupported`. Packet and reply
  formats are unchanged.
- **Stops no longer wait behind I/O deliveries when a motion's interrupt
  rules are added or removed.** Adding and removing the rule of a Move until
  signal or Probe search no longer waits for the I/O devices' deliveries
  (as for global rules already), so a Stop, a motion
  start and the collision checks no longer wait behind a Mock simulation step
  or an Apply installing I/O devices. In Mock, a rule added at the very moment
  a simulation step changes several signals may see that step half done, as
  on real hardware, where signals never change together. The execution host
  starts all of its scheduler threads when it starts, in both resource
  profiles, so no request waits for a thread to be created on first use.
- **Interrupt rule states no longer wait for the disk.** The Program runner's
  `interrupt_state.<rule_id>` keys and the Global rules panel take each
  global rule's state from the execution host's memory, as its event stream
  reports it, and no longer wait until the rule's History row is written;
  during a slow disk `notify` keys no longer go without a value and `stop`
  keys no longer lag. A trip that starts and ends between two of these
  reports no longer shows `tripped` in the key or the panel, for `stop` and
  `notify` rules alike; the Stop and the hold of a `stop` rule are
  unchanged, and History still lists every transition. The ready rule-state
  baseline of the event stream and the `events` reply no longer has
  `through_sequence` (inside `manyforge.execution_event_stream.v2` and
  `manyforge.execution_event_page.v3`).
- **The Manager's status files no longer wait for the disk.** The Manager
  still rewrites `manager-source.json`, `logical-scene-source.json` and
  `scene-runtime-source.json` every 500 ms (its heartbeat to the Headless),
  and `viewer-pose-sessions.json` on change, but no longer syncs them or their
  directory. Readers still see one complete record. After a power loss a torn
  status file is replaced at start-up instead of stopping the Manager from
  starting.
- **The Program runner's cycle journal is written with SQLite
  `synchronous=NORMAL`,** like the operation journal and the Manager's
  stores (before: `FULL`). After a power loss the next start's report may
  miss the journal's last records.
- **A Stop naming another application start, or none, now says why it was
  widened.** An operation or Program group Stop sent over HTTP with a missing
  or other `application_start_id` still acts as Stop all and is never
  refused; its Stop record and reply now carry `widen_reason` `stale_start`,
  `requested` `operation` and the reason `recognized_stop_start_not_current`
  (before: `none`, `stop_all` and no reason), and the reply's `command` is
  `recognized_stop` (before: `stop_all`). The record keeps the caller's
  source label. A Stop whose body is invalid is answered with `command`
  `recognized_stop` (before: `malformed_stop`); when the Program group Stop's
  path and body name different runs, or a Stop on the control WebSocket or
  `/api/control/commands` has an invalid payload, its record now carries the
  caller's source label instead of `recognized_stop_ingress`.

### Removed

- **The `ur5_roboplan` model (`universal_robots.ur5_roboplan`, OD-283).** No
  example used it; UR5 cells use `universal_robots.ur5e` with a gripper
  component. What only it used went too: the installed-package model-resource
  fallback in the deployment build, the `remove_unused_xacro_namespace` URDF
  projection, the CI preparation of `.docker/roboplan` for generated checks
  and Composer tests, and its old behavior test fixture.
- **The Apply time bound (OD-270).** An Apply is no longer ended
  `apply_timed_out` after the sum of its components' budgets; an Apply step
  ends only on its own events, and the code `apply_timed_out` is gone.
- **The public Program Stop.** `POST /api/program/runs/{program_run_id}/stop`
  and the control command `program_stop` are gone. The Program runner's own
  Stop routes (`/stop`, `/motion-stop`, `/full-stop` and
  `/discard-full-stop` on its private port) are gone too.
- **The Program Full Stop.** `POST /api/program/runs/{program_run_id}/full-stop`
  and the control command `program_full_stop` are gone; Halt
  (`POST /api/execution/halt`, control kind `halt`) replaces them.
- **The Manager's component-process Stop.** The Manager commands
  `stop_component_process`, `component_process_stop_result` and
  `component_process_stop_offer` are gone; they served the forced "close
  Scenario" flow removed in 0.2.0.
- **Takeover and reconciliation of a previous start.** Owner epochs, the
  Manager-epoch replacement, in-place execution host replacement,
  cell-admission claim reconciliation, orphan-goal reconciliation and
  `POST /api/program/authoring-transactions/reconcile-owner` are removed:
  nothing from a previous run is adopted.
- **The POSIX reference runtime adapter** and its reference product
  verifier; the Manager runs only the execution host.
- **The execution host's `--manyforge-managed-manager-state-root` argument.**
  The host no longer opens the Manager's publication store at start-up; it
  never built anything from it, because every start publishes the empty cell.
  The Manager no longer passes the argument, and the host refuses it as an
  unknown option. The Manager keeps its own `--manager-state-root`.
  *Integrators:* nothing changes when ManyForge is started through a launcher
  or the Manager.
- **Stop fingerprints.** Stop replies and records no longer carry
  `requested_selector_digest` or `captured_scope_digest`.
- **`effect_pending` and request tombstones** in the operation journal and
  its events.
- **In-place History upgrades.** A History file is never converted to a newer
  format.
- **Unused operation-journal tables and self-checks.** The operation journal
  no longer writes the tables `operation_participants`,
  `operation_resources` and `operation_error_details` (the operation state is
  in each record's payload), no longer re-reads and compares its snapshot on
  every write, and its Stop event index is no longer unique.
- **The Kernel's Apply-fence file.** The execution host keeps its Apply
  fences in memory; `execution-state/kernel-apply-fence.sqlite3` and its
  `.lock` are no longer created, and taking an Apply fence no longer waits
  for the disk.
- **The Apply fence re-read.** The Manager no longer asks the execution host
  to re-read a fence it has just taken, so an Apply makes one exchange fewer;
  the `MFNKAFR` Rehydrate request and the fence state "release pending" are
  gone. Removed from the catalog: `configuration_fence_rehydration_failed`.
  *Integrators:* drop handling for the removed code.
- `--operator-readiness-timeout` of `scripts/dev-workbench.py`; the operator
  launcher's `standard` start no longer has a readiness timeout
  (`--readiness-timeout-s` is still accepted and used only by `isaac`).
- **Error codes that nothing produces.** Removed from the catalog:
  `component_lifecycle_recovery_catalog_unavailable`,
  `component_lifecycle_recovery_observation_unavailable`,
  `component_lifecycle_recovery_port_unavailable`, `manifest_set_mismatch`
  and `original_owner_required`. *Integrators:* drop handling for the removed
  codes.
- **Scene recovery when the Scene store is opened.** Every start creates a
  new, empty Scene store, so there is nothing to recover. Removed from the
  catalog: `scene_projection_recovery_uncertain`,
  `scene_projection_rejected_rollback_proven` and
  `scene_request_recovered_before_projection`. *Integrators:* drop handling
  for the removed codes.
- **Identity, sequence and digest checks on the private liveness messages.**
  The Manager, the execution host and the Program runner no longer compare
  the cell, Manager, receiver, start identity, policy, bundle or required-set
  identity of a liveness message with values of the same start, recompute
  its digests, or require strictly increasing heartbeat numbers; within one
  start they cannot differ. Removed from the catalog:
  `heartbeat_identity_mismatch`, `heartbeat_sequence_not_strict`,
  `manager_liveness_identity_mismatch` and `receiver_clock_out_of_range`.
  *Integrators:* drop handling for the removed codes.
- **The History sequence-gap mark.** Operation events in History
  (`manyforge.operation_history_event.v2`) no longer carry
  `native_sequence_gap`; it is gone from the History detail and from History
  exports.
- **`recovery_ready` in the History health.** `GET
  /api/execution/history/health` (`manyforge.async_historian_health.v2`) no
  longer carries `recovery_ready`, which was always false.
- **`storage_fault` in the stored values.** The stored values
  (`manyforge.persistent_key_values.v2`) no longer carry `storage_fault`,
  which was always null, and the Stored values panel no longer has its alert.
- **More error codes that nothing produces.** Removed from the catalog:
  `control_file_watch_unavailable`, `headless_source_snapshot_unavailable`,
  `logical_scene_source_unavailable` and `scene_runtime_source_unavailable`.
  *Integrators:* drop handling for the removed codes.
- **Error codes of the removed component lifecycle machinery and other codes
  that nothing produces.** Removed from the catalog: the
  `component_lifecycle_*` codes `admission_invalid`,
  `admission_invariant_failed`, `catalog_mismatch`, `configuration_stale`,
  `current_snapshot_mismatch`, `effect_uncertain`, `facts_stale`,
  `partial_effect_observed`, `primitive_known_no_effect`, `scope_unresolved`,
  `state_reconstructed` and `transition_missing`; the `native_candidate_*`
  codes `catalog_mismatch`, `component_missing`, `controller_binding_mismatch`,
  `controller_generation_mismatch`, `controller_membership_incomplete`,
  `controller_mismatch`, `domain_mismatch`, `generation_stale`,
  `membership_incomplete`, `owner_unavailable`, `plan_changed`,
  `plan_mismatch`, `provider_mismatch`, `registration_mismatch` and
  `source_failed`; `snapshot_digest_mismatch`,
  `snapshot_identity_not_canonical`, `snapshot_shape_invalid`,
  `component_stream_acknowledgement_required`,
  `stopped_node_state_unreadable` and `log_path_invalid`.
  *Integrators:* drop handling for the removed codes.

### Fixed

- **No false component fault while the xArm arms (OD-310).** Enabling or
  recovering a real xArm pauses its joint-state and I/O streams for about
  3 s while the vendor driver restarts its controllers; the arm and its I/O
  showed that as a component fault ("stream stopped arriving") that latched
  the cell and needed an acknowledgement. While the adapter's own arming
  runs, the arm shows *Arming the robot* instead; its Enable still verifies
  the streams before it succeeds and fails typed if they never return.
- **No fault from components leaving the cell (OD-311).** Apply and Load now
  take leaving components out of the cell before stopping their processes,
  so their streams stopping (for example the xArm I/O stream) is no longer a
  fault of a cell member.
- **Changed recovery causes ask for confirmation again (OD-312).** When the
  causes to recover change after the operator confirmed them (an e-stop C2
  appearing), the activation now says *The causes changed since you
  confirmed them. Review them and confirm again* and offers the confirmation
  (error code `component_recovery_confirmation_changed`), instead of failing
  with "Cell state changed".
- **A loaded machine no longer refuses motion through the alarm-attention
  heartbeat (OD-307).** Headless gave each publication of the operator-alarm
  motion attention to the Kernel 200 ms; six slower answers in a row (about
  2 s) let the Kernel's copy age out, so Run, Resume and recovery were refused
  although the Kernel was answering. A publication now waits for the Kernel's
  answer, the Kernel's closed connection or Headless's own shutdown; the
  Kernel's 2 s freshness bound alone judges whether its copy is current.
  Publication counts no longer have an `abandoned` outcome.
- **Program forensic records are no longer dropped on a slow machine
  (OD-309).** The Program Runner's delivery of diagnostic captures to the
  Historian gave each request 0.25 s and its shutdown 2 s; a slower Headless
  answer counted the record as lost, and a slower shutdown raised a shutdown
  error. Only the connection is now limited (as for runner commands); the
  shutdown waits for the one delivery in flight.
- **A slow execution host no longer fails the Manager's Stops (OD-306).**
  The Manager's exchanges on the host's Stop control socket (the
  carried-object-lost signal and Stop, and the Halt at the application stop
  with its reads of the Stop's state) gave up after 250 ms. A slow but live
  host then made the carried-object-lost Stop read `carrier_stop_unavailable`
  and the planned application stop end incomplete (exit 74, an unclean
  shutdown reported at the next start). These exchanges now have no time
  limit, like the Program Runner exchange: each ends on the host's reply, on
  the host closing or refusing the connection, or on the application stop
  (typed `application_stopping`; at the application stop's Halt, a second
  stop request).
- **The execution host is stopped without holding the adapter's lock
  (OD-308).** Stopping the host held the adapter's main lock for the whole
  drain (seconds, no limit), so every other host call waited behind it. The
  unit is now marked busy `stopping` while the host drains with no lock held:
  other calls get the typed `runtime_unit_launch_in_progress` answer (phase
  `stopping`) at once, and the host still counts as present until it is gone.
- **The scene status never goes back to an older value (OD-302).** The
  Manager publishes the `logical_scene` and `scene_runtime` status sections
  from the command strand and from the Apply lane. A slower publication could
  replace a newer value with the older one it had read, until the next
  publication; a wait for a Scene commit could then end and a later read
  still show the revision before it. Each value now carries the number of
  the read it was built from, and the status board keeps only a value whose
  number is above the one it holds, decided in the same lock-free swap.
- **A held Manager is noticed after a reconnect (OD-304).** When the status
  link dropped and came back while the Manager's loop was held, Headless
  showed the Manager as answering until its silence bound and then changed
  to "not answering" without waking the control state and viewer; on-demand
  reads were right, pushed updates waited for the next frame. The readers are
  now woken when that silence ends.
- **Move To "Face down" faces down.** It set the TCP to the base frame's
  orientation, so the tool's approach axis (Z) pointed up. It is now a half
  turn about X: Z points straight down.
- **An omitted `target_reference` or `offset_reference` says what it means.**
  It showed as "frame · Select a frame", as if a required choice were
  missing; it now reads *Not set*, or *Same as target_reference* for
  `offset_reference` (the catalog default).
- **Hovering Move preview highlights `target_reference` and
  `offset_reference`** when the copy changes or clears them, as one field.

- **The Composer works from another machine over plain http.** Opened by IP
  address (for example `http://<host>:3000`), the Program reference check
  never ran: it hashed the Draft with the browser's `crypto.subtle`, which
  browsers only offer on HTTPS or `localhost`. The Properties panel then
  showed every target and frame as unavailable and offered no TCPs. The
  check no longer hashes in the browser; a stale answer is still discarded
  by the Draft's generation.
- **An unchecked reference is no longer an invalid edit.** Until the Draft
  is validated, a target, frame, body or signal field shows its value as
  *not checked yet* instead of reporting an invalid local edit that
  **Discard edit** could not clear.

- **A stop request ends every wait on the execution host at once.** A
  SIGTERM or SIGINT to the Manager (`compose-dev.sh stop`, `docker stop`)
  while the host was still starting, or while a Scene commit or an Apply's
  acceptance waited on a busy host, was not seen until the host answered, so
  the orderly stop (planned Halt, process stop, records written) did not
  start and Docker killed the Manager after its grace period. Such a wait now
  ends at once with `application_stopping`: a running Manager then runs its
  stop sequence (a second stop request forces it as before); a Manager still
  starting ends its start (the host's launch is ended, the listed processes
  are stopped, records are written) and exits with status 70.
- **A read right after a Scene commit shows the commit again (OD-293).**
  Since the Manager publishes its state on its status stream (OD-216), the
  Headless answered a Scene commit before its own view of the logical scene
  had received the new revision, so a read just after the reply could still
  show the previous scene (Load reported a false "Initial scene may be
  incomplete"). `POST /api/scene/transactions` now answers a successful
  commit once that view shows the committed revision, a newer one or another
  active bundle, graph or scene; when the Headless loses its status
  connection to the Manager, or shuts down, the success reply is returned at
  once. A Manager that only missed its status tick (a long commit holds its
  loop) does not end the wait. No time limit applies to this wait.
- **A read right after a Program's pose-observation latch shows it too
  (OD-294).** The Program runner's latch of pose observations into the scene
  between nodes (before a motion, before pick planning, after a
  `simulation.reset` node) went straight to the Manager, so a read just after
  it could still show the previous scene. It now goes through the Headless
  (`GET /api/scene/runtime-owner`, `POST /api/scene/runtime-latch`), which
  answers a latch that committed observations once its view of the logical
  scene shows the latch's revision, under the same rules as a Scene commit;
  a latch that committed none is answered at once. Its refusals keep their
  typed codes. The runner no longer opens the Manager's command socket.

- **A failed run cleanup no longer leaves Reset `stopping` forever (OD-279).**
  When releasing an ended run's resources failed, the run's tick retried it
  every tick (a flood of `program_ticks_late`) and Reset waited without end.
  The cleanup is now retried only by a Reset: the Reset ends failed with
  `program_cycle_recovery_required` (`details.cause_code`
  `program_run_cleanup_failed`), the cycle needs recovery, and each further
  Reset retries the cleanup once; Reset completes once it succeeds.
- **A `hold` rule that trips while a move is being planned holds that move
  (OD-263).** The rule's Stop now also covers the held run's motion in its
  scope that is not sent yet, as the operator's Stop does: the move is
  stopped before sending (no effect), its node holds, and once the rule
  clears Resume plans it again. Before, the move was refused at its send
  with `rule_holds` and its node failed.
- **A held failure of a move that never started offers Continue, Retry and a
  manual result (OD-263).** When the failed operation was already retired
  (for example a `fail_node` rule or an alarm refusing the move before
  sending), the hold kept the retired operation as its owner task, so
  Continue, Retry and the manual result stayed disabled and only Halt ended
  the run. The hold now has no owner task and its offers follow the node's
  recovery policy.
- **A Stop during a motion take-over keeps the run held (OD-264).** A
  take-over newcomer that the Stop ended before it was sent (no effect)
  failed its node with `operation_stopped`, and the run then failed with
  `program_terminal_scope_not_settled`. Its node now holds as for any motion
  the Stop prevented, and Resume makes a fresh attempt. A newcomer whose
  effect is uncertain (`motion_takeover_cleanup_unsettled`) still fails.
- **A Stop during a motion take-over keeps the run held also after the new
  motion started (OD-269).** A take-over newcomer that the Stop ended after it
  was sent (effect settled) still failed the run with
  `program_terminal_scope_not_settled`. The Kernel now keeps its remaining
  motion, as for any stopped motion, and its node holds; Resume plans only
  the rest (a relative move is not applied again). When the rest cannot be
  captured (a Cartesian path stopped before the hand-over, or a send whose
  outcome is not settled), Resume's attempt is refused as Resume of such a
  stopped motion is, with `operation_recovery_invalid`
  (`cartesian_resume_progress_unavailable` or
  `motion_continuation_dispatch_unsettled`).
  Until the old motion's Stop ends, such a newcomer is shown stopping, not
  intervention required, so the run waits instead of failing; it is
  intervention required (`motion_takeover_cleanup_unsettled`) only when that
  Stop ends without settling (OD-272).
- **A Stop during a motion take-over is accepted at once (OD-175).** The
  Kernel recorded a take-over in one step that held the robot's engine and
  participant locks under the lock a Stop needs, so a Stop arriving then
  waited for the whole record. The take-over now checks everything that can
  fail first, records the change under the Kernel lock alone, then completes
  the engine's swap outside it. A new motion that the controller aborts or
  cancels during the hand-over ends as that motion's own Failed or Stopped
  result; the robot is held either way.
- **The Deployment workspace read no longer fails while an Apply publishes
  (OD-265).** `GET /api/deployment/workspace` reads the Manager publication
  once. When that read was not ready it read the execution-ready Scenario as
  well; if the Apply finished between the two reads, that second shape
  made the reply a 500 `composer_internal_failure`. The read now shows the
  publication as not ready, and the next poll shows it.
- **The simulated PLC no longer aborts at exit on a loaded machine (OD-259).**
  `sim_plc` ran its ROS executor on a daemon thread and waited at most 2 s for
  it at exit; when that ran out, Python ended the thread inside rclpy's wait
  and the process aborted. It now stops the executor and waits for the thread
  to end, with no time limit.
- **The Program runner no longer drops records when it stops on a slow
  machine (OD-266).** Its shutdown waited at most 2 s for the event
  follower, 2 s for each of the two liveness threads, 5 s for the tick
  worker, 1 s for the Program-cycle journal and 1 s for the stored values;
  when one ran out, the newest journal records or stored values were not
  written, and a late tick worker failed the shutdown with "Program tick
  worker did not stop". Each step now waits until its thread has ended, with
  no time limit, in the same order. The journal's shutdown line now reads
  `Program-cycle journal records not written in this start: queue full N,
  failed N` (the `not drained` count is gone).
- **Apply offers "Reset run and Apply" again while a run is stopped or held
  (AUD-4).** The run's authoring lock was checked before the Reset-and-Apply
  chain, so Apply stayed disabled with "Program execution is active" and the
  operator had to Reset by hand. The run's lock no longer blocks Apply; the
  chain states its own reasons (for example while robots still move). The
  tooltip now reads "A Program run is active; editing resumes after Reset or
  when the run ends", and a manual motion's says "Editing resumes when it
  ends" (it also covers Deployment edits).
- **A failed Program tick worker is logged, named and fences the cell
  (OD-267).** When a tick worker failed, the Program Runner stopped ticking
  Programs for good but logged nothing, every later New, Execute or Reset was
  refused with a generic code (some saying "try Reset again"), and the cell
  stayed admitted. Now the failure is logged once as
  `manyforge_fault code=program_tick_worker_failed` with its traceback; the
  refusals carry the new code `program_tick_worker_failed` ("Program Runner
  failed": stop ManyForge, start it again and report the logs); and it is a
  Runner fault that fences the cell like a failed BB key publication, but
  never clears until ManyForge restarts, so a running Program is halted. The
  Runner-loss failure predicate `program_runner_publication_fault` is renamed
  `program_runner_fault` and covers both causes; the Kernel's readiness
  decoder now accepts it (it accepted only the three liveness predicates, so a
  Runner fault during a run, the BB publication one included, never reached
  the Kernel and the run was not halted). The alarm "Program Runner
  lost during a run" is now "Program Runner lost or failed during a run" and
  shows its cause message as its headline.
- **The Manager's start-up warning names its cause (OD-261).** Instead of
  "socket is not an exact same-user socket" for every case, it says
  "socket does not exist yet (the process has not started or is not ready)"
  when the socket is missing, which is normal at start, and "socket is not a
  socket owned by this user" otherwise.
- **A Load refused as an incomplete Scenario document names the cause
  (OD-260).** The refusal `scenario_activation_incomplete` now carries flat
  `details`: `member` (`program.yaml` or `deployment.yaml`), and for a Program
  that cannot be built `cause_code` and `path` of its first diagnostic plus
  `diagnostic_count`. The Load dialog shows them, for example "Scenario
  document is incomplete (program.yaml, forest). The Program needs exactly one
  top-level node, …", or "…: deployment.yaml is empty."; before, it showed
  only "Scenario document is incomplete".
- **A refused execution event subscriber is told why (OD-254).** When the
  execution host already served its 8 event-stream subscribers, a ninth saw
  its connection reset ("Connection reset by peer") instead of
  `execution_event_subscribers_full`, because the host closed it without
  reading the subscription it had already sent. The host now reads that
  request first, waiting at most its 100 ms subscribe limit, then sends the
  refusal. The client still logs it and retries with backoff.
- **Load, New and Execute keep working after many Loads in one start
  (OD-256).** Manager's status carried every Apply its journal kept, and after
  some 35 to 40 Loads it grew past its size limit, so Load, New and Execute
  were refused (`manager_projection_unavailable`,
  `program_applied_selection_unavailable`) until restart. It now carries at
  most three Apply records: the running one, the one that installed the active
  configuration and the newest finished one. Older Applies stay readable one
  at a time through `apply_status` and in History; the Deployment panel lists
  the three. A Load whose reply was lost is matched automatically while its
  Apply is among them, otherwise by Recheck. Persistent blackboard values now
  follow the Program the Program runner actually activates; the
  `applied_program_not_observed` fault is gone (the stored-values page loses
  `apply_observation_fault`, `manyforge.persistent_key_values.v3`), the
  committed activation loses `committed_applies`
  (`manyforge.committed_scenario_activation.v6`), and the register file is
  now `persistent-keys.v5.json`: stored values start empty once.
- **A move refused by a global I/O rule just before it starts no longer
  blocks the robot (OD-258).** The move failed with no effect, but its
  operation stayed held until New, so the robot's next move (for example a
  recovery branch) was refused. It now ends at once and the run goes on, as
  for a move refused by an operator alarm.
- **A failed motion is retried automatically again, and its hold offers
  Continue (OD-257).** The Kernel reported a failed execution as
  `retry_ready` (or `reset_required`) while its terminal cleanup still ran,
  before it could be closed, so the Program node took that as final: no
  automatic retry, and a held failure offered Retry but never Continue. A
  failed execution now reports `waiting` (`terminal_cleanup_pending`) until
  its cleanup ends, as a stopped one already did, and the cleanup's end is
  always republished. The Program node waits for a decided assessment, failed
  or stopped, without its former limit of 100 rereads.
- **Starting after an unclean shutdown no longer ends the application (OD-255).**
  Composer read the previous-session report itself and, when Headless had not
  yet filed it, exited, so the Manager ended the application with status 72.
  The warning now comes only from Headless's alarm "ManyForge did not close
  correctly last time", shown once Headless has filed the report; Composer's
  health no longer has `workbench_session_notice` and Headless's health no
  longer has `workbench_previous_session_registration`.
- **A request, in particular a Stop, is no longer dropped when its sender is
  slow to send it.** The execution host closed a connection unread when its
  request did not arrive within 100 ms of the connection being taken (1 s for
  ordinary requests), so a briefly paused sender could lose a Stop. The host
  now waits for each request without a time limit and serves whichever
  connection has sent one, so a connection that has not sent yet holds up no
  other request.
- **ROS is shut down in order when the execution host or the Program runner
  exits.** The execution host left its ROS connection to be ended as a side
  effect of the process ending, after the adapter families' code had already
  been unloaded. The Program runner kept its simulation-control ROS
  connection open when its start failed. Either could crash the process at
  exit. The host now ends its ROS connection explicitly before unloading the
  adapters, and the runner closes its simulation-control connection on every
  exit.
- **An Apply works while an unchanged component's process is dead.** The
  host rebuilt such a component but then checked it as kept, so the Apply
  failed with an unknown effect and authoring stayed blocked until New. The
  Apply now rebuilds it like a replaced component and reserves it, so no
  component action runs on it meanwhile; afterwards the Apply prepares it
  as it prepares a replaced component (nothing is enabled). A failed
  prepare is reported on its row like a replaced component's.
- **New clears every failed Apply that still holds the cell.** New's release
  asks the Kernel what each ended, failed Apply still holds (its claim, its
  fence or both) and releases it, also when the fence was never confirmed to
  the Manager, the Apply failed after publishing its candidate, or an earlier
  release's outcome was unknown; a release whose outcome is unknown is asked
  again by the next New. Before, such an Apply locked authoring until a
  restart (`authoring_not_ready`), and New did not release a claim whose
  release the heartbeat was retrying (later Applies stayed `apply_busy`
  until it settled). Acknowledge is unchanged.
- **Execute no longer stays "Executing…" after Halt, with Resume and Reset
  disabled.** After Halt, Execute resumes the run, whose first tree tick
  holds the motion the Halt stopped; the run can go from halted straight back
  to held without the browser ever seeing it running. Composer waited for
  that running state, so Execute stayed busy and Resume, Run, Retry and Reset
  stayed disabled until the page was reloaded. Composer's pending Program
  commands now clear on the first state that shows the command took effect or
  that the state it was sent from is gone, never on one passing state only:
  Execute (a captured run in any state), Execute after Halt, Halt (a new run
  revision, or the run ending), Reset (a later cycle), group Run and Resume (a
  newer hold revision). An unconfirmed Halt still waiting for
  motion is dropped when the run is halted or ends, and a Reset waiting for
  motion to stop asks its question once the run has ended.
- **An invalid Stop stops the cell instead of nothing.** A Stop whose body
  or payload is invalid (on the Stop HTTP routes, the Program group Stop
  route, the control WebSocket or `/api/control/commands`), whose fields are
  invalid (targets unsorted or repeated, an empty, oversized or NUL-containing
  id or label, an out-of-range expected revision), whose request key or
  attribution is invalid, or which names an unknown target was refused and
  stopped nothing. It is now accepted as Stop all (`widen_reason`
  `malformed` or `unknown_target`); an invalid Halt is accepted as a Halt.
  An invalid attribution is recorded as unverified. On the control WebSocket
  and `/api/control/commands` an `operation_stop`, `stop_all` or `halt` no
  longer needs `expected_execution_owner_epoch`. Other commands with an
  invalid payload are still refused. The error codes
  `normalized_stop_intent_invalid`, `normalized_full_stop_intent_invalid` and
  `stop_request_attribution_invalid` no longer exist.
- **The assistant can be enabled again.** The ROS overlay's installed scripts
  ran under the image's system Python instead of the application's virtual
  environment, so the assistant host started its bridge without a module the
  bridge needs and Enable failed with "controller launch exited with status
  0". The point-cloud source's observer bridge had the same defect. The
  overlay is now built with colcon running under the virtual environment's
  Python.
- **Mock inputs can be set from the Tool & I/O panel again.** With a Scenario
  loaded, the panel took the Deployment Draft for unapplied (a Scenario
  Deployment carries no revision), so it offered no **Set true** / **Set
  false** button and no declared-source hint, for example for
  `curtain_blocked` in `mock_lite6_light_curtain_rule`. It now uses the same
  Draft-equals-Applied check as the Deployment actions.
- **A move at a mounted tool's TCP no longer needs the Program to name the
  tool.** A Program that never referenced the robot's mounted gripper (or only
  commanded it) failed its first **Current** move with "TCP target/frame
  association is absent or ambiguous" (`runtime_motion_endpoint_unresolved`),
  for example `mock_lite6_motion_preemption`, `mock_lite6_motion_retry`,
  `mock_lite6_intervention_hold` and `mock_lite6_light_curtain_rule`. A move's
  TCP, in every selector form, now resolves its frame and contact bodies from
  the moving robot's TCP list, on every lane. The dual-arm examples use
  **Current** again.
- **Apply checks TCP selectors.** A specific TCP that is not on the moving
  robot's list (`active_tcp_unknown`), whose tool is not mounted on that robot
  (`tcp_tool_not_mounted`) or whose frame matches several entries
  (`runtime_motion_endpoint_ambiguous`), and **Default TCP of** a component
  without a default TCP (`default_tcp_unavailable`), are reported by reference
  validation and refuse Apply, instead of failing only when the move runs.
- **Gripper status nodes work on a gripper running as its own component.**
  **Check gripper status** and **Wait for gripper status** failed with "target
  has no unique qualified observation owner"
  (`execution_target_observation_unavailable`), and a pneumatic gripper was
  always refused. They now report the command state: for a position gripper,
  reached is the controller's result; for a pneumatic gripper with a valve
  output, reached is the delivered output plus the dwell, without a finger
  position. A pneumatic gripper that is display-only or switches its valves
  through mapped I/O has no command state: Apply refuses the node
  (`gripper_status_unavailable`). `mock_lite6_pick_and_place` and
  `mock_ur10e_pick_and_place` check the gripper's status after opening it.
- A **Default TCP of** a component without a default TCP now fails with
  `default_tcp_unavailable` instead of `end_effector_tcp_unavailable`.
- **A Stop during a goal send can no longer hang an arm's motion.** When a
  Stop reached a goal before the controller accepted it, and the acceptance
  arrived while another goal was being sent to the same controller, the two
  could wait on each other for good. The cancel that becomes due on acceptance
  is now sent from the Stop lane, never from the acceptance callback; if it
  cannot be scheduled, the component reports a fault.
- **A Stop that arrives while a motion is being started now ends correctly.**
  A Stop that came after a move was released to its robot but before the
  move was sent (while the robot's tool data was applied, the collision
  monitor was prepared or the goal was about to go out) kept the robot still,
  but ended as failed ("Addressed Stop names a stale prepared motion"), and
  every later Stop failed the same way until a restart. Such a Stop now waits
  until the start step has finished and then ends as what really happened:
  stopped if the goal had gone out, cancelled before the start with no
  effect if the Stop came first. The robot is held at once either way; only
  the Stop's own ending waits, for as long as the tool-data step and the
  monitor preparation take. Manual moves and the reset-position move behave
  the same. A goal that such a Stop holds back while it is being handed to the
  controller is now refused as `execution_port_stop_in_flight` (before:
  `execution_port_submit_refused`). When a Stop still names an outdated motion, the error's details
  now name each field that did not match (`mismatched_fields`, with the
  motion's `session_state`, `expected_session_state` and `dispatch_gate`).
- **A motion that takes over from a running one no longer stays pending for
  good when a Stop cancels the take-over.** When the new motion might already
  have been sent and the old motion's Stop was not confirmed (for example
  because that Stop failed and halted the cell), the new motion stayed
  pending and could be neither recovered nor reset. A take-over cancelled by
  any Stop now ends such a motion at once as intervention required with its
  effect uncertain (`motion_takeover_cleanup_unsettled`); the operator
  recovers or resets it. A new motion that was provably not sent still ends
  as cancelled before the start with no effect. A motion queued behind it
  also ends as cancelled before the start by that Stop when the take-over's
  own Stop failed (before: failed, `predecessor_handover_failed`).
- **Stop all, Halt and the cell Stop no longer send stop commands again to a
  robot whose stop is already confirmed while its operation waits for the
  operator;** the released version stopped such a robot again.
- **A Program Stop is no longer delayed by the disk, and is sent even if its
  record cannot be written.** The Program runner wrote "stopping" to its cycle
  journal and waited for the disk before it sent the Stop of a running
  Program, and a failed write meant the Stop was not sent at all. It now
  sends the Stop first and records it afterwards, as Program Full Stop
  already did; a failed record is logged and does not affect the Stop.
- **The Program runner can no longer hang for good when the Manager's
  heartbeat returns after a pause while a command is in progress.** The
  heartbeat that reconciles the runner with the Manager waited for the
  running command while holding the runner's liveness state, and a second
  waiting command then waited for that state: neither could go on, and no
  further command, heartbeat or Manager-loss Stop was handled. The heartbeat
  now waits without holding that state; if the runner's liveness changed
  meanwhile, the heartbeat is refused and the Manager's next one reconciles.
- **A Stop or take-over on a real robot no longer speeds the arm up for an
  instant.** Its replacement trajectory started at a fixed 20 ms guess of
  when the controller would take it, 12–17 ms further along the path than
  the arm was, so the controller jumped ahead for one cycle (3–5 mrad at
  moderate speed) and the arm sped up to catch up. Real lanes now stamp the
  replacement with a start time on the controller's own clock, as Mock
  already did, so it starts exactly where the original is. Isaac still uses
  the estimate.

## 0.2.1 – 2026-11-10

### Breaking changes

- **The AI assistant is a Deployment component.** The chat bridge runs only as
  the process of an `assistant` component that references an `ai_model`; the
  workbench and operator launcher no longer start it, port 8100 and
  Composer's `--assistant-bridge-url` are gone. A Deployment needs an
  assistant component for the AI tab. See the assistant cookbook.
- **Assistant formats:** `maintained_assistant_profiles.v2.json`,
  `manyforge.assistant_mode_projection.v2`, `manyforge.assistant_mode_index.v2`,
  `manyforge.assistant.bridge_health.v2`,
  `manyforge.composer_assistant_profile_aliases.v2` and
  `manyforge.retained_assistant.v3`. A Deployment applied by an earlier build
  is refused until it is loaded again.
- **Motion defaults bind by name.** A motion field inherits the Program
  parameter of the same name; a renamed parameter (for example
  `cycle_velocity`) is no longer a motion default.
- **Component types without `.fixed_scale` variants**, a required
  `runtime_scale` on every robot lane row, and the removed
  `kernel.set_runtime_scale` node and `set_operation_runtime_scale` command.
- **Removed Deployment keys:** `gripper_result_timeout_s` (lane) and
  `delivery_result_timeout_s` (gripper target); a Deployment that sets them is
  refused.
- **Reference validation request** is
  `manyforge.program_reference_validation_request.v3`.
- **Error codes:** `response_rejected` and `composer_draft_stale` are retired
  (an unknown assistant tool is the per-call `unknown_tool`; stale Drafts are
  `composer_draft_revision_stale` or `composer_workspace_stale`).

### Added

- **The AI assistant is a component** (kind `assistant`,
  `manyforge.assistant`, at most one per cell; Add component > AI assistant).
  Its row names the chat's `ai_model` (`model_component_id`) and an assistant
  profile with a chat mode (`assistant_profile_id`). Prepare starts its host,
  Enable starts the bridge on a loopback socket with an ephemeral port and
  publishes the URL, Disable stops it (running requests end `cancelled`, the
  history is dropped); activity is `busy` during a request, the `bridge`
  stream shows its health, and a host or bridge exit is `fault_process_exited`.
  The AI tab says why it is disabled. Chat and Program runs never overlap:
  Composer refuses a chat request while a run exists
  (`assistant_program_active`) and Execute while a chat request runs
  (`execution_assistant_turn_in_progress`). New refusals:
  `assistant_component_absent`, `assistant_component_not_enabled`,
  `assistant_ai_model_not_enabled`, `assistant_component_duplicate`,
  `assistant_profile_has_no_chat_mode`. See the
  [assistant cookbook](docs/operations/ASSISTANT_E2E_COOKBOOK.md).
- **`ComponentState.endpoints`** (`[{role_id, url}]`, only while enabled):
  the URLs a component serves; clients may act on them, unlike `details`.
- **The assistant declares Program contact policies.** The `composer-assistant`
  mode offers `program_draft_upsert_contact_policies` and
  `program_draft_remove_contact_policies` (26 tools), the Draft edits of the
  Program contact policy editor, so it can author a planned pick
  (`planning.plan_pick_sequence` needs a `contact_grasp` policy). The edits
  stay in the Draft for review and Apply. See
  [Assistant provider contract](docs/reference/ASSISTANT_PROVIDER_CONTRACT.md#mode-and-tools).

### Changed

- **Motion defaults inherit by name; inserts keep what is set; copies keep
  their internal references.** A motion node's `velocity_scale`,
  `acceleration_scale`, `translation_tol_m` and `blend_radius_m` inherit the
  Program parameter of the same name, field by field. A Program parameter
  with another name (for example `cycle_velocity`) is no longer recognised as
  a motion default. Inserting a node or subtree (also replace, change kind
  and the Pick/Place subtree) keeps every literal and value source it brings,
  at every depth, and binds only unset fields; the palette and change kind
  leave the four fields unset. Copy, Paste and Duplicate rename
  `node_outcome.<node>` references between the copied nodes. These fields may
  now read any numeric value source; when the move starts, a value above the
  Program `velocity_scale`/`acceleration_scale` refuses the move with
  `motion_value_above_program_limit` (never clamped). The Motion defaults
  panel works per declared field and counts dynamic nodes;
  `program_draft_update_motion_defaults` takes only the declared fields and no
  `parameter_bindings`. See [Motion defaults](docs/authoring/MOTION_DEFAULTS.md).
- **Assistant formats**: the mode projection
  (`manyforge.assistant_mode_projection.v2`) names `assistant_component_id`
  and each mode's `runs_in` instead of `provider`; the mode index
  (`manyforge.assistant_mode_index.v2`) adds `assistant_component_id` and is
  empty without an assistant component; the profiles file is
  `maintained_assistant_profiles.v2.json` (no `provider_alias`); bridge
  `/health` is `manyforge.assistant.bridge_health.v2` `{status, activity}`;
  `GET /api/deployment/assistant-profiles` is
  `manyforge.composer_assistant_profile_aliases.v2`
  (`{profileId, chat, modelEndpointAliases}`). The Deployment-level
  `assistant_profile_id` now only carries runtime prompt templates and model
  aliases; the chat alias `assistant_model` is bound by the assistant
  component and refused in `assistant_model_components`. A saved Deployment
  with a Deployment-level chat profile and no assistant component loads
  without chat; nothing is converted.
- **The assistant sends no sampling parameters by default** (it sent
  `temperature: 0`), so the model's or server's defaults apply. The assistant
  profile's optional `request_contract.sampling: {temperature?, top_p?,
  top_k?}` sends exactly the fields it sets; out-of-range values are refused.
  See [Assistant provider contract](docs/reference/ASSISTANT_PROVIDER_CONTRACT.md).
- **A constrained regeneration does not think.** With `reasoning: on`, the
  assistant's one-call argument repair sends
  `chat_template_kwargs: {enable_thinking: false}`.
- **Reference validation sends model sources by digest.** The Composer sends
  `model_source_closure_digest` instead of the full model-source closure when
  Headless holds the prepared candidate (request
  `manyforge.program_reference_validation_request.v3`, exactly one of the two
  fields); Headless refuses an unknown digest with `model_sources_unknown` and
  the Composer resends the full closure once.
- **An emergency stop is a normal event on UFACTORY machines.** Load (Prepare)
  only connects, works with the e-stop pressed, and leaves the latched
  controller error (C1–C3) as reported: a stop that gates motion, not a fault.
  Clearing it is explicit: Recover the machine, or Enable the arm. Enable is
  refused with `robot_estop_active` while the e-stop stays pressed, and a
  member's Enable or Reset position with `owner_estop_active` while its machine
  is stopped. **Enable all** recovers a stopped machine first and prepares what
  is not prepared. See
  [Troubleshooting](docs/operations/TROUBLESHOOTING.md).
- **Speed changes apply to motion already running.** A new speed value goes
  straight to the joint trajectory controller's speed scaling input with a
  rate-limited ramp; the motion's time limit follows the applied speed.
- **Grippers on `parallel_gripper_action_controller`** (ros2_controllers). A
  command completes on its action result, not on feedback.
- **ROS 2 Lyrical built from source** (sync 2026-10-05) in the workbench image,
  with ros2_controllers 6.10.1 and ros2_control_cmake 1.0.0; the UFACTORY
  driver is pinned to the fork commit `3654c9a`.
- **AI assistant panel** restored to the 0.1.0 layout as a dock: conversation
  with Draft-change summaries, the model in use, orientation fields and tool
  calls; it stays open beside the 3D view and keeps the conversation when
  closed.
- **The node catalog documents every node.** Each entry says what it does and
  when it completes or fails; every parameter and every value type
  (`schema_types`) has a description. Parameters and type properties accept
  `description`; a catalog test fails when one is missing.
- **The AI assistant sees nodes through the catalog.** It may author every
  stable node whose capabilities the active Deployment offers (the palette's
  nodes; no per-mode node list). Headless builds the node and tool
  descriptors from the loaded catalog at startup; the stored
  `assistant_instrument_registry_source.v1.json`, its generator and the
  profile `nodes` list are gone. The prompt lists `id: summary` per node; the
  tree tools take one generic node shape and are a few KB instead of about
  60 KB each; `catalog_read` returns full descriptions, parameters and the
  value types they use.
- **The assistant's input is generated and concise.** The system prompt is
  rules, the cell, an outline of the Draft and the nodes by category (about
  2k tokens instead of about 20k with the full Draft JSON); tools are
  top-level (about 13 KB instead of 45 KB) and name their argument types,
  which `catalog_read` resolves; `program_read` reads one subtree by
  `instance_id`; edit results show `{ok, changed, diagnostics_new, diagnostics_other}` (diagnostics this edit caused, and the count already open). The bridge
  checks shapes and types only: an incomplete node is a Draft diagnostic, as
  in the GUI.
- **The assistant sees the cell's real ids and rules.** Composer runs one reference validation per assistant request; the prompt lists each component's targets, frames, input and output signals and mount, and the Deployment's interrupt rules, from the candidate's selector facts, which gain `rules` (`rule_id`, `scope`, `on_trip`, `active_at_start`, `condition`).
- **Assistant edits report reference diagnostics.** A committed assistant edit returns `referenceDiagnostics` from the same reference validator as the GUI (OD-28); the model sees the new ones in `diagnostics_new` and counts the open ones, including those open at the request's start.
- **Assistant argument errors name the field.** A rejected call gives
  `assistant_tool_arguments_invalid` listing every error with its field path
  and expected shape, e.g. `node.parameters.position: expected
  coordinate_position {…}`. Argument text that is not valid JSON quotes where
  it breaks (or the trailing text to remove); a placeholder such as `""` or
  `"null"` for an optional id says to omit it; a type name in
  `catalog_read entry_ids` points to `types`; `@root` given while the Draft
  has no single root node names the top-level nodes.
- **Stuck-loop recovery** (mode setting `stuck_loop_recovery`, default on):
  the second same-class failure of a tool adds a typed `recovery` hint to the
  tool result; the fifth ends the request with a clarification.
- **Node catalog matches what the nodes do:** `io.wait_for_input` `edge`
  offers only `level`; `assistant.build_scene_selection` offers only
  `image_source: none` and no longer lists the unused `image_snapshot_*`
  parameters; `assistant.query_model` `timeout_s` has no catalog default, so
  an omitted value uses the endpoint's `default_timeout_s`; `timer` declares
  its failure outcome (`input_unavailable`); the pick synthesis and motion
  option types carry their defaults (catalog schemas accept `default`).
- **The gripper node owns its completion deadline.** `gripper.command_position`
  fails with `gripper_result_timeout` when the gripper has not reported done
  `completion_timeout_s` after `command_duration_s` (pneumatic: after the
  delivery alone). The default is 5 s (was 30 s, never enforced);
  `tool_completion_timeout_s` of the Pick and Place planning nodes follows the
  same rule. The component lane key `gripper_result_timeout_s` is removed; the
  Robotiq example Programs set 15 s.
- The unused gripper target key `delivery_result_timeout_s` is removed from
  Deployments; a Deployment that still sets it is refused.
- **Assistant nodes need a usable model query.** `assistant.query_model`,
  `assistant.build_scene_selection` and `assistant.validate_scene_selection`
  require the new cell capability `assistant.model.query`, offered when the
  Deployment's assistant settings have a model endpoint and at least one
  prompt template. The palette, the AI assistant and Program validation
  derive it like any other capability; the palette reason
  `model_not_configured` is replaced by `capability_not_offered`.
- Retained assistant settings are `manyforge.retained_assistant.v3`; a
  Deployment applied by an earlier build is refused until it is loaded again.
- **A robot's lane row declares `runtime_scale: supported | unsupported`**
  (required in every robot `lanes.<lane>` row; a tool row has none): whether
  its adapter's arm controller accepts runtime speed scaling. The arm's
  runtime-scale qualification in the Deployment follows the declaration, and
  so does the lane's speed scaling. Load refuses with
  `component_runtime_scale_mismatch` when the declaration differs from the
  generated arm controller (only a position-only JointTrajectoryController
  accepts speed scaling). The Mock, Isaac and xArm rows declare `supported`;
  behaviour is unchanged.

- Reference validation reuses its prepared candidate while the Deployment and
  its model sources are unchanged (one cached candidate, replaced on change),
  so a Program edit re-runs only the reference checks.
- **Native builds run before the workbench starts, not inside its startup
  timeout.** `scripts/compose-dev.sh start` (workbench and operator runtime)
  first runs `python3 scripts/dev-workbench.py build` in the workbench image;
  `MANYFORGE_DEV_START_TIMEOUT_SECONDS` then bounds readiness only.
  `compose-dev.sh build-native` runs that step alone; the Isaac operator runs
  it as its own call (45 min bound) before start. `serve` no longer builds: it
  refuses with the build step to run when a native artifact is missing. Apply
  and Load never build.
- **Assistant Draft refusals keep their typed code.** A refused assistant
  Draft call's `validation_error` result carries `detail.code` (for example
  `draft_arguments_invalid`, or `assistant_callback_arguments_invalid` for
  Composer's schema check). The model's tool result shows that code, and
  stuck-loop recovery counts repeats per code instead of per
  `validation_error`.
- **The assistant prompt's Draft outline lists contact policies** (`id: mode`,
  each zone's body pairs and its maximum penetration or release evidence), so
  the model no longer needs `program_read` to see them.

### Removed

- **The launcher-started assistant bridge**: the workbench and the operator
  launcher no longer start it, port 8100 is no longer used, and Composer's
  `--assistant-bridge-url`, `MANYFORGE_ASSISTANT_BRIDGE_HOST`/`_PORT`,
  `components.assistant_bridge` in Composer's `/api/health` and the
  `direct`/`nemoclaw` provider kinds are gone.
- **`manyforge_assistant_bridge/supervisor.py`**, the unused availability
  reducer of the superseded assistant supervisor.
- **The `kernel.set_runtime_scale` Program node** and its capability
  `execution.runtime_scale.operation_scoped`. The speed control in the GUI
  (runtime scale control) is unchanged.
- **The `.fixed_scale` component-type variants.** Each robot and tool has one
  component type, `<model>.component`; the compiler selects it directly.
- **The operation-scoped speed command `set_operation_runtime_scale`**
  (execution host, Headless and Program Runner clients, Kernel
  `set_runtime_scale`). Speed changes go through runtime scale control.

### Fixed
- The operator launcher creates its state directories owner-only, so it no
  longer refuses a directory it created itself on hosts whose umask is 0002.
- Program reference validation works in the workbench and the operator
  runtime: the launcher builds the Core Python module that Headless uses for
  it, and Headless accepts candidate-sized reference-validation requests (the
  Deployment's model sources made them exceed the standard body bound).

- Every AI assistant request failed with `assistant_projection_stale`; scene
  tools offered stale frame references.
- Experimental constrained regeneration (`constrained_regeneration`): an
  upstream failure of the regeneration call (e.g. vLLM refusing an oversized
  grammar with HTTP 400, or a timeout) no longer ends the request; the
  original call and its error stand. A node without a known `node_id` and
  further children use a compact generic node shape, and container children
  carry no item bound in the grammar (the validator still enforces it), so
  the grammar stays small.

## 0.2.0 – 2026-11-02

0.2.0 rebuilds how a cell is modelled and run: every lane runs on ROS 2 with
the stock joint trajectory controller, every component follows one state
model, and planning moves to RoboPlan 0.8. Files written for 0.1.0 do not
load; start from the migrated examples in `examples/`. ManyForge is still not a
safety system ([Safety](README.md#safety)).

### Breaking changes

- **Direct Scenario references.** Older Scenario projects using assignments
  must be re-authored with direct component, target, frame, and signal references.
- **Component model v2.** Every component reports one state (lifecycle
  offline / not prepared / prepared / enabled / fault, activity idle / busy /
  unknown, stream freshness) and offers the actions Prepare, Enable, Disable
  and Recover. See [Component model](docs/reference/ARCHITECTURE.md#component-model).
- **Machines: owners and members.** A vendor machine (`ufactory.lite6_machine`,
  `ufactory.uf850_machine`) is an owner (driver process, connection,
  controller errors, power) with members (arm, controller I/O, tool I/O). A
  UFACTORY robot is always placed as a machine; members can be deactivated
  (`active: false`), not removed. See
  [Machines](docs/reference/ARCHITECTURE.md#robot-controllers-owners-and-members).
- **Derived cell latch.** The cell latches only when a component is in fault,
  offline or of unknown activity after a Stop, or faults while something
  executes; it clears by itself when every component is healthy and idle.
  Program nodes, a lost grasp and interrupt rules never fault the cell. See
  [Faults and the cell latch](docs/reference/ARCHITECTURE.md#faults-and-the-cell-latch).
- **One readiness result** gates Execute and Resume (`GET /api/program/readiness`,
  `/ws/control` key `run_readiness`): every active component enabled, no
  latch, no rule holding, required inputs fresh. See
  [Run readiness](docs/reference/ARCHITECTURE.md#run-readiness).
- **Load and Apply leave components prepared, never enabled**, on every lane.
  Press Enable, **Enable all** or **Activate and execute**; scripts, CI and
  MCP clients must call Enable after Load.
- **All lanes on ROS 2 Lyrical** with `ros2_control` and the stock joint
  trajectory controller 6.10.0: Mock (mock hardware), Isaac Sim (attach-only)
  and Real (UFACTORY xArm family). See
  [Deployment lanes](docs/reference/ARCHITECTURE.md#deployment-lanes).
- **Native lane removed:** the non-ROS replay runtime
  (`manyforge.native_execution_runtime`), its settings, Apply path, fixtures
  and the MoveIt jerk import (`--import-moveit-jerk`). Mock on ROS replaces it;
  the last commit that contains it is `0703ea48` on `dev`. "Native runtime" is
  now "execution host".
- **Close removed.** **New** empties the cell and always works; **Load** is
  New, then Apply of the chosen project. See
  [Load, New, Activate, Execute, Run](docs/operations/DEVELOPMENT_WORKBENCH.md#load-new-activate-execute-run).
- **Deployment changes** (`manyforge.deployment_intent.v2`): machine members
  with `owner`, `role` and `active`; Stop settings per robot target under
  `components[].target_settings.<target>.controlled_stop`; attachment
  `collision_exclusions`; planner, clearance and Cartesian timing defaults per
  robot. Removed: per-stream `severity` and `recovery` (only `budget_ns`
  stays), `policies.interrupt_config`, `interrupt_sources`,
  `interrupt_policies`, `idle_behaviour` and `full_stop`.
- **Program changes** (`manyforge.program.v2`, node catalog 2.9.0):
  `planning_profile` is replaced by the `planner` parameter,
  `max_blend_deviation_rad` by `blend_radius_m`; the robot-role `tcp` frame
  alias is gone (one name per frame). The 0.1.0 formats
  (`manyforge.program.v0`, `manyforge.deployment.v0`, loose files) are
  replaced by Scenario projects.
- **Removed endpoints** (Composer and Headless): all `/api/cclc/*`,
  `/api/component-overview`, `/api/execution/stop-fault` and
  `/stop-fault/recover`, `/api/execution/cell-recover` (and `/abort`),
  `/api/execution/force-close`, `/api/manager/canonical-empty-selection`.
  Composer only: `/api/activation-preparations`,
  `/api/deployment/draft/preview` and `/draft/apply` (now
  `/api/deployment/preview` and `/apply`), `/api/scenario-documents/load` and
  `/new` (now `/api/scenario/load` and `/new`), `/api/manager/apply` and
  `/api/manager/deployment-candidates/preview`. See the
  [Composer](docs/reference/REST_API.md) and
  [Headless](docs/reference/HEADLESS_REST_API.md) contracts.
- **Site settings are required for the Real lane:** robot addresses live in a
  `manyforge.site.v1` file (`MANYFORGE_DEV_SITE_SETTINGS`, read at start); a
  real machine names its key (`configuration.device_address_ref`), never the
  address. See [Real robot setup](docs/operations/REAL_ROBOT_SETUP.md#site-settings-the-robots-address).
- **xArm driver from the ManyForge fork:** the image builds
  `pastoriomarco/xarm_ros2` branch `lyrical-no-gazebo` at commit
  `46aa1147d99963a8357b89744633db428746667b` (upstream `lyrical` plus the
  `xarm_io_states` topic and the `system_control` service). The upstream
  driver lacks both. See the [workbench guide](docs/operations/DEVELOPMENT_WORKBENCH.md#install-one-build-one-start).
- **Stop modes and settings:** up to two fallback modes after the chosen one
  (`soft_on_path` → `spring_back_hold` → `spring_back_fast`), then always a
  hard stop; deceleration time default 1 s, at most 2 s; per-joint deceleration
  is written to every lane's controller (`max_deceleration_on_cancel`), so
  Isaac now uses the Deployment's values. See
  [Controlled Stop profiles](docs/operations/STOP_PROFILES.md).
- **Recovery and acknowledgement:** nothing acknowledges a Stop or a fault.
  Recover cell, Force close, Stop-fault recovery and the operator's "clear
  latch" are gone; Recover the faulted component and the latch clears.
  Component faults and the latch never clear by acknowledgement. See
  [Recovery, acknowledgement, and alarms](docs/reference/ARCHITECTURE.md#recovery-acknowledgement-and-alarms).
- **Global interrupt rules:** a trip is the operator's Stop on the rule's
  scope, then gates Resume, Execute and manual motion while the condition
  holds. "Full Stop, operator clears", the `latched` key state, the source-loss
  latch and "Motion waits" are removed; `active_at_start` defaults to `false`.
  See [Interrupts](docs/authoring/INTERRUPTS.md#4-global-rules-deployment).
- **Launcher defaults:** profile `native` is now `standard`; `--instance-id`
  defaults to `workbench` (state folder and journald tag follow it) and
  `--cell-id` to `cell`. Stop a running older workbench before the first
  0.2.0 start.
  See the [operator runbook](docs/operations/MANYFORGE_OPERATOR_RUNBOOK.md).
- **Journals reset:** run history, Stop and operation journals from earlier
  builds are not read or converted; History starts fresh.

### Added

- **History records component actions and Applies.** Every component action
  (`component_action_finished`) and every Scenario Load/New, Deployment
  Apply/Revert and Program Apply/Revert terminal (`apply_finished`) appears in
  History with its outcome and typed error code and message, including actions
  refused before they started. See
  [Runtime events](docs/operations/OBSERVABILITY.md#runtime-events).
- **Component build spec:** each component is built only from its spec; its
  fingerprint is the spec digest, so Apply restarts a component exactly when
  something it is built with changes. See
  [Component build spec](docs/reference/ARCHITECTURE.md#component-build-spec).
- **Planner block:** `search` (`rrt`, `rrt_connect`, default `rrt_connect`),
  `optimize` (`first`, `rrt_star`, `best_of_n`), collision check step and node
  budget; Deployment default with a per-motion `planner` override. See
  [Planner block](docs/reference/ROBOPLAN_ADAPTER_NOTES.md#planner-block).
- **Corner blending:** `blend_radius_m` per Follow Cartesian path move
  and per waypoint rounds corners so the tool runs through them; 0 keeps the
  exact corner. See [Cartesian paths](docs/reference/ROBOPLAN_ADAPTER_NOTES.md#cartesian-paths).
- **Cartesian timing:** `cartesian_timing` `constant_speed` (default)
  or `time_optimal`, per move with a Deployment default.
- **TCP limit inside time scaling:** every move is timed to keep the
  active TCP within 0.98 of its speed limit; the speed check runs on the
  active TCP only. See
  [Time-scaling and the TCP speed limit](docs/reference/ROBOPLAN_ADAPTER_NOTES.md#time-scaling-and-the-tcp-speed-limit).
- **Motion timing:** a per-robot Deployment setting
  `motion_timing` for joint and pose goals, shown in the Execution host
  configuration card. `smooth` is the default: TOPP-RA within the joint
  limits, then one uniform stretch under the TCP limit (gentle
  starts and stops). `fast` puts the TCP bound inside TOPP-RA,
  quicker with abrupt acceleration changes. Cartesian paths follow
  `cartesian_timing`. Changing it restarts nothing.
- **Collision clearance:** planned and validated moves keep the
  Deployment's `collision_clearance_m` (default 1 mm) from obstacles;
  per-move `clearance_m` overrides it. See
  [Collision validation](docs/reference/ARCHITECTURE.md#collision-validation).
- **Check fresh plans before dispatch:** a per-robot Deployment
  setting `collision_check_fresh_plans` (default on), shown in the Execution
  host configuration card: ManyForge's collision engine checks every waypoint
  of a newly planned move before it starts. Changing it restarts nothing. See
  [Collision validation](docs/reference/ARCHITECTURE.md#collision-validation).
- **Mount collision exclusions:** arm–tool pairs that can never touch are
  listed on the attachment (`collision_exclusions`) and not checked; the
  Lite 6 and UF850 examples carry them. See
  [Mount collision exclusions](docs/reference/ROBOPLAN_ADAPTER_NOTES.md#mount-collision-exclusions).
- **Contact pairs per request:** the active contact-grasp pairs travel with
  each plan and IK request, so a contact-policy change keeps the planner
  worker. See [Planner scene](docs/reference/ROBOPLAN_ADAPTER_NOTES.md#planner-scene).
- **Gripper Stop near the target:** a gripper already within its
  `stop_finish_tolerance` finishes its goal instead of being cancelled. See
  [Stop near the target](docs/authoring/GRIPPERS.md#stop-near-the-target).
- **Wait for the set duration:** `gripper.command_position`
  `wait_for_duration` completes after `command_duration_s` on every lane. See
  [When a gripper command completes](docs/authoring/GRIPPERS.md#when-a-gripper-command-completes).
- **Real xArm motors on only at Enable:** Prepare connects and clears
  errors with the motors off; the arm's Enable switches them on. Machine
  actions **Power off** and **Reboot**. See
  [What each action does on an xArm](docs/operations/REAL_ROBOT_SETUP.md#what-each-action-does-on-an-xarm).
- **Reset robot position on Isaac:** Isaac robots declare
  `reset_position`, like Mock: the trajectory controller off, the
  Deployment's initial joints written once through the stock writer to
  Isaac's joint commands, the controller back on to hold them. Refused with
  `simulation_not_playing` while the simulation isn't playing. See
  [Isaac lane](manyforge_isaac_adapter/lane/README.md).
- **xArm I/O from the controller's real-time report** (`xarm_io_states`,
  100 Hz): controller and tool I/O as machine members, controller-owned
  outputs read-only.
- **Components page:** component list and machine cards with state, next
  action, Prepare all / Enable all and the controller's status details.
- **Deployment Preview → Apply:** the Preview lists each component's
  disposition and whether it restarts; Apply restarts only those. Fields show
  effective values with their defaults (`GET /api/deployment/effective`).
- **Tool & I/O tab:** each signal's observed value, source and age, and manual
  output writes. Programs and manual writes share one write path
  (`POST /api/io/{signal_id}/set`).
- **Outside changes as a signal:** `<output>.changed_outside` for outputs with
  read-back, and the **Clear outside change** node. See
  [Signals](docs/authoring/INTERRUPTS.md#signals).
- **Rule control:** the **Set rule active** node, `active_at_start`, and per
  rule after the Stop `hold` or `fail_node`; Notify publishes
  `interrupt_state.<rule_id>`. See [Interrupts](docs/authoring/INTERRUPTS.md).
- **Vendor-neutral fault codes** (`estop`, `protective_stop`,
  `limit_violation`, `drive_fault`, `communication`, `external_control`, …)
  with the vendor's original code alongside.
- **Point-cloud source component** (`manyforge.pointcloud_source`) on every
  lane, shown in the 3D view.
- **Ordinary-motion jerk limits** on every lane when the Deployment switch is
  on (planned by RoboPlan; nothing extra is sent to ROS).
- **Tools as components:** grippers mounted on a robot flange, per-component
  TCPs and default TCP, the **Active TCP** and the **Set TCP** node; payload
  follows attach and detach. See [TCPs](docs/authoring/TCPS.md).
- **Pneumatic grippers on I/O:** valve outputs and optional open, closed,
  pressure and workpiece-grasped inputs from any I/O component; each gripper
  node picks its `required_inputs`. See [Grippers](docs/authoring/GRIPPERS.md#pneumatic-grippers).
- **Grasp lost** as a Program event (`on_grasp_lost`): Stop, detach at the
  observed pose, typed outcome. See
  [Grasp lost](docs/authoring/INTERRUPTS.md#grasp-lost-as-a-program-event).
- **Component streams:** per-stream freshness budgets; a robot's or I/O
  device's stale stream is a fault, a sensor's only shows stale.
- **Isaac pose source** as a `pose_source` Deployment component, with
  per-object pose settings on the Object tab.
- **Measured ghost:** the live viewer shows the measured robot pose with its
  freshness.
- **Robots as data:** component descriptors and packages under `components/`.
  See [Adding a component](docs/authoring/ADDING_A_COMPONENT.md).
- **Composer Scenario projects** (`scenario.yaml`, `deployment.yaml`,
  `program.yaml`, `assignment.yaml`) with Draft, Apply, Discard, Save, Save
  As, Load and Export; project folders outside the repository from the site
  file. See [Project folders](docs/operations/DEVELOPMENT_WORKBENCH.md#project-folders).
- **Programs:** persistent Blackboard keys, expressions, node rules (Move
  until signal, Probe search) and automatic motion retries. See
  [Blackboard keys](docs/authoring/BLACKBOARD_KEYS.md) and
  [Expressions](docs/authoring/EXPRESSIONS.md).
- **AI model components:** `ai_model` Deployment components (several per
  Deployment) for the Composer AI tab; tokens only from `MANYFORGE_AI_*`
  variables. See the [assistant cookbook](docs/operations/ASSISTANT_E2E_COOKBOOK.md).
- **Runtime history** with a disk bound and up to five previous sessions;
  logs, evidence and motion traces are disk-bounded too. See
  [Observability](docs/operations/OBSERVABILITY.md).
- **Development workbench:** `./scripts/compose-dev.sh build` and
  `start` / `status` / `stop` on one ROS 2 Lyrical image for every lane. See
  the [workbench guide](docs/operations/DEVELOPMENT_WORKBENCH.md).
- **Example Scenarios** for Mock (`mock_*`), Isaac (`sim_*`) and Real
  (`real_*`), including Lite 6 pneumatic pick and place on the real robot.

### Changed

- **RoboPlan 0.8.0:** constant TCP speed on linear moves; free-space paths
  differ for the same seed; IK restarts randomize only the group's joints.
- **Rounded Cartesian corners are resolved finely:** with `constant_speed`,
  a move with a blend radius is resolved at least every twentieth of the arc
  radius, so it no longer slows down as a whole.
- **Pre-dispatch collision check:** runs on the trajectory's own waypoints
  (the clearance covers the spline) for cached moves, moves with a contact
  policy and, unless the robot's Deployment turns it off, fresh plans; a
  failing fresh plan is replanned.
- **Isaac Sim is attach-only:** you start Isaac Sim and open the scene;
  ManyForge never loads a world or plays, pauses or resets the simulation by
  itself. Replaces 0.1.0's simulator reset with
  `simulation_control.reset.resume_play_after_reset`. See
  [Stack setup](docs/operations/STACK_SETUP.md).
- **A simulation that isn't playing** never blocks Enable, Activate or
  Execute; new motion on it is refused as an operator Stop
  (`simulation_not_playing`), so Program nodes can play the simulation again.
- **Lanes replace 0.1.0's deployment modes** (`composer_only`,
  `commanded_sim`, `real_robot`): each component names its `lane` (`mock`,
  `isaac`, `real`).
- **Real robot lifecycle:** 0.1.0's supervised Lite 6 transport and owner
  liveness rules are replaced by the machine's Prepare and Recover, which
  restart the driver when it is not connected.
- **Transport controls:** **Execute** starts the Program held and each
  motion group has **Run**, **Stop**, **Resume**, **Halt** and **Reset**
  (0.1.0 had one Run/Stop/Reset pill).
- **Manual output writes** are refused only while motion executes or the cell
  is latched; the last write wins.
- **A failed Apply step** no longer stops the others: every affected
  component is still prepared and the result lists each outcome; nothing is
  rolled back.
- **New and Load ask once** when the cell isn't empty, listing what they stop,
  plus the unsaved-Draft warning.
- **Example Scenarios renamed** by lane prefix and scope; artifact ids are
  unchanged.

### Removed

- 0.1.0's native execution backend for simulated lanes: replaced by the Mock
  lane on ROS.
- Pre-dispatch collision sampling **between** a trajectory's waypoints (along
  the executed spline, at the collision-check step): removed with the
  collision clearance; the check now covers the trajectory's own waypoints
  (10 ms grid) and the collision clearance covers the spline's deviation.
  Last implemented on `dev` at commit `0703ea48` (introduced in `53cc751e`; not in 0.1.0):
  `manyforge_core/src/validation_sampling.cpp`,
  `manyforge_core/include/manyforge_core/trajectory/validation_sampling.hpp`,
  and its use in `component_lifecycle_plan_validity.cpp`.
- 0.1.0's runtime status popup (`/api/runtime/status`) and
  `POST /api/runtime/external/{provider_id}`: replaced by `GET /api/components`,
  the `/ws/control` key `component_state` and the Components page.
- 0.1.0's unified launcher (`scripts/launch.sh`, `scripts/demo-*.sh`,
  `scripts/lib/`): replaced by `./scripts/compose-dev.sh` and
  `manyforge-operator`.
- 0.1.0's assistant supervisor probe (`assistant_supervisor.py`) and the
  legacy mux provider: replaced by `ai_model` components and their endpoint
  stream health.
- 0.1.0's topic-based command-gate node: command admission is the Kernel's.
- 0.1.0's `ExecutionKernel::acknowledge_intervention` and the Run-side
  auto-acknowledge: replaced by the derived cell latch.
- 0.1.0's real-robot cell file (`manyforge.real_robot_cell.v1`) and the Lite 6
  supervised commissioning example: replaced by machines and the `real_*`
  Scenarios.
- The loose compiled example Deployments (`examples/*.deployment.yaml`):
  replaced by the Scenario examples.
- The "Universal Robots I/O states" and "Universal Robots set_io" signal
  sources (no model used them; there is no real UR lane).
- `Dockerfile.ros-lyrical-real-xarm` and `docker-compose.realtime.yaml`: one
  Lyrical image serves every lane.
- The leftover Force close machinery (the Kernel's `arm_force_close` and
  `force_close_operations`, the execution host's `force_close` command) and
  its error codes.

### Fixed

- The runtime lookahead no longer stops a move that leaves a contact:
  it compares the plan with itself.
- Component actions are no longer refused when unrelated ROS nodes start or
  stop: only the publisher count of the component's own topics counts.
- An interrupt rule sees every write to a key it reads, in order, before the
  next write or motion: short pulses still trip it.
- A gripper Stop at the end of its stroke no longer races the stock
  controller's cancel.
- A gripper Stop no longer hangs when its cancel arrives just as the goal
  finishes (the stock controller then sends no result): the controller's
  acceptance of the cancel ends the command, and the Isaac gripper bridge now
  holds the fingers before accepting, like the stock controller. A Stop
  also sends no cancel when the controller reported the goal reached or the
  node's `command_duration_s` has passed.
- A rule with `hold` now holds the run when it trips while nothing in its
  scope moves, instead of failing the next motion node.
- xArm: an output write answered `ret=1` counts as accepted; an output shown
  unknown clears when the I/O stream reports it.
- An e-stop held during recovery, or a degraded Stop, no longer wedges the
  lifecycle or silently closes motion admission.
- An Apply that fails before any effect releases the authoring claim.
- An Apply that fails after it started changing the cell no longer locks
  authoring until a restart (`authoring_not_ready`): New (and Load, which
  starts with a New) releases its claim and empties the cell.
- Kernel exit after about 20 Load cycles (Apply journal checked at startup).
- A Stop journaled under a stale owner epoch no longer locks the cell
  ("waiting for durable record").
- A leaked gripper action node and its exit crash.
- Pneumatic finger collision state, a Program cycle Reset race, UR10e Isaac
  Load (`relative_references`), Program editor redraw on every status update.

### Known issues

- Fast DDS 3.6.2 can crash a ROS process with SIGSEGV while it shuts down
  ([eProsima/Fast-DDS #6599](https://github.com/eProsima/Fast-DDS/issues/6599));
  see [Troubleshooting](docs/operations/TROUBLESHOOTING.md#component-process-crashes-on-shutdown).
- rclcpp 32.0.x (Lyrical) can abort a controller process with
  "ExecutorNotifyWaitable::is_ready: Internal error, got index out of range" while it
  shuts down (about 1 in 50 teardowns; no effect on the Load or Stop). Fixed upstream in
  rclcpp 33.1.0 ([ros2/rclcpp #3174](https://github.com/ros2/rclcpp/pull/3174)).
- `time_optimal` Cartesian moves can overshoot the planned TCP speed between
  trajectory samples by up to about 1.4×; `constant_speed` (the default) does
  not. See [RoboPlan adapter notes](docs/reference/ROBOPLAN_ADAPTER_NOTES.md).
- **Many different Loads:** the deployment content stores refuse new content
  after about 1,024 Loads with different content in one Workbench session
  (repeated Loads of the same content don't count). Stop and start the
  Workbench to clear it. Fix planned for 0.2.1.
- **Fast DDS shared memory:** a killed ROS process can leave a stale Fast DDS
  shared-memory port, after which long-running ManyForge processes stop reaching
  whichever component reuses that participant id. The workbench therefore runs
  DDS over UDP (`FASTDDS_BUILTIN_TRANSPORTS=UDPv4`). Under
  `ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST`, rmw_fastrtps forces shared memory
  back on, so prefer the default (`SUBNET`).
- **Rare controller freeze:** in Load soak tests, the stock `ros2_control_node`
  froze about 3 times in 55 teardowns (joint states stop, SIGINT ignored); the
  Load recovered through the controller process kill. Under investigation.
- **Isaac speed:** the arm controllers follow wall-clock time; keep Isaac Sim at
  about real time or moves can abort on path tolerance. See
  [Troubleshooting](docs/operations/TROUBLESHOOTING.md#isaac-slower-than-real-time).

## 0.1.0 – 2026-07-29

First tagged release (`v0.1.0`, `main` at `8ae05265`): the publication-readiness
baseline and the hardening done before the tag. Items that 0.2.0 removes or
replaces are listed in its Removed and Changed sections.

### Added

- **Structured backend fault taxonomy (arm + gripper)**: ros2_control backend
  faults carry a stable `reason_code` (e.g. `tracking_error_exceeded`,
  `gripper_goal_rejected`) with measurements through the execution digest
  (`errorDetails`), with operational severities and externally publishable
  `MANYFORGE_*` fault codes. Gripper faults that previously surfaced as bare
  `tree_failed` prose are now classified end-to-end. A C++/Python parity test
  guards the taxonomy against drift.
- **Standard ROS 2 diagnostics surface**: `manyforge_ros.diagnostics_bridge`
  publishes `diagnostic_msgs/DiagnosticArray` on `/diagnostics` from the
  Composer digest (one status per active fault, taxonomy-mapped, OK heartbeat
  when healthy). Depends only on `diagnostic_msgs` — works with any
  diagnostics consumer.
- **ros2_medkit integration (day 0)**: new `manyforge_medkit_adapter` package
  forwards core faults to an AUTOSAR-DEM-style fault manager (FAILED on
  latch, PASSED healing stream on clear, CRITICAL bypasses debounce, SOVD
  discovery hint), verified against a real `fault_manager` lifecycle.
  Install/test/operate runbook at `docs/operations/ROS2_MEDKIT.md`.
- **Failure archives + event-recorder hardening**: ERROR-class incidents
  persist a freeze-frame archive across reloads; the event recorder writes
  off-lock via an async JSONL writer, rate-limits observation polls, and
  synthesizes semantic execution events across poll-skip windows so terminal
  transitions are never silently dropped.
- **Scheduler priorities**: `IScheduler::schedule(...)` accepts a new
  `SchedulerPriority` argument (default `Safety`, backwards-compatible for
  existing callers). `SimpleScheduler` runs `Safety` and `Monitoring`
  callbacks on independent worker threads so a Safety callback blocked on a
  long-running lock cannot starve a Monitoring watchdog. The planning-timeout
  watchdog in `ExecutionKernel::execute()` is now tagged `Monitoring`. New
  regression test
  `NativeSchedulerTest.MonitoringLaneFiresWhileSafetyLaneIsBlocked` enforces
  non-starvation.
- **Kernel API**: `ExecutionKernel::acknowledge_intervention(principal_id, reason)`
  is the explicit, audited path for clearing `kInterventionRequired`. It emits
  a `kInterventionAcknowledged` event with the supplied principal and reason,
  mirroring the existing `acknowledge_completed` pattern.
- **Cycle-manager Run-side auto-ack**: when the kernel reports
  `InterventionRequired` on Run from `STOPPED` and the leftover state is
  provably execution-local (no active streaming/direct-control lease, no
  running intervention session), the cycle manager automatically
  acknowledges it through the new kernel API. Otherwise
  Run fails closed with a structured reason.
- **Direct-control and streaming observability**: direct-control WebSocket
  paths now have bounded timing checks, structured event draining, rejection
  reasons, and stress coverage for end/new-begin races.
- **Runtime velocity scaling**: in-flight trajectories are retimed when the
  operator changes the velocity scale, instead of stopping and restarting the
  action. Streaming backends also read the runtime scale per dispatch tick.
- **Native Composer viewer and direct jog surfaces**: Composer gained native
  robot/object control affordances, cartesian field jogs through the
  follow-target stream, command-authority gating, and bounded async-store
  behavior tests.
- **Move-To ghost visualization**: unreachable Move-To previews now render
  the full gripper visual subtree where available, rather than relying only on
  the TCP link mesh.
- **Cylinder scene primitive path**: scene authoring and backend surfaces now
  keep cylinder primitives available where RoboPlan supports them.
- **Core kernel** (`manyforge_core`)
  - Bounded-stop / pause / reset state machine with `InterventionRequired`
    terminal state for software-stop failures.
  - Execution timeout enforcement with bounded drain.
  - Collision-monitoring policy with configurable period.
  - Late-callback guards so a stale FJT result cannot overwrite a
    monitor-triggered failure.
  - Resync-after-intervention protocol gated by a fresh observed state.
  - Thread-safe `ManualScheduler` (callbacks fire outside the scheduler lock);
    explicit `ExecutionKernel` worker join before member teardown.
- **RoboPlan adapter** (`manyforge_roboplan`)
  - Native execution backend for simulated lanes.
  - `ros2_control` execution backend with `commanded_sim` and `observed_robot`
    source modes, tracking-error monitor, peak-tracking-error telemetry, and
    `resync_required` recovery.
  - Direct use of upstream RoboPlan `Scene::addMeshGeometry` API (the LIFO
    workaround for missing-upstream-API is retired).
  - Support-contact collision policy with per-query allowance (no global
    scene-mutating sweeps in the hot path).
- **Composer** (`manyforge_composer`)
  - FastAPI backend + React/ReactFlow frontend for behavior-tree authoring.
  - Three deployment modes: `composer_only`, `commanded_sim`, `real_robot`
    (detected from deployment YAML).
  - Runtime status surface (`/api/runtime/status`) with the profile-aware
    popup pill + per-component rows.
  - External-supervisor registration endpoint
    (`POST /api/runtime/external/{provider_id}`) so launchers can feed
    additional component status into the popup.
  - File-backed failure archives with age + byte-budget FIFO cleanup.
  - Heartbeat endpoint (`/api/infra/heartbeat`) for external watchdogs.
  - AssistantOverlay gated on `deployment.assistant.enabled`.
- **Assistant modes + bridge** (`manyforge_assistant_bridge`)
  - Bounded-autonomy bridge serving the assistant-provider HTTP contract
    against an OpenAI-compatible upstream (vLLM).
  - Two production lanes: `nemoclaw` (direct vLLM, port 8100) and `openclaw`
    (sandboxed OpenClaw gateway, port 8200 - production default since
    2026-05-07).
  - Mode-scoped MCP wrapper enforcing per-mode tool catalog.
  - Periodic `/compact` neutralization of chain-session cascades (iter-32
    production recipe).
  - New `assistant_supervisor.py` long-running probe poster that feeds
    Composer's runtime-status surface with vLLM / proxy / OpenClaw / bridge
    readiness rows.
- **Behavior + Composer viewer** (`manyforge_behavior`, `manyforge_composer`)
  - py_trees-based behavior-tree runner with `CycleManager`
    (run/pause/stop/reset, intervention sessions).
  - Native 3D scene visualization and control-panel surfaces.
- **ROS bringup** (`manyforge_ros`, `manyforge_ros_bringup`)
  - Order-tolerant `isaac_demo_supervisor` ROS node that loads the Composer
    program/deployment once Composer + Isaac + arm/gripper actions are all
    reachable, then triggers a home reset through the normal execution
    backend.
  - Isaac gripper action bridge translating `control_msgs/GripperCommand` into
    Isaac's raw `JointState` command topic.
  - Topic-based command-gate node (fail-closed by default).
- **Unified launcher** (`scripts/launch.sh`)
  - NemoClaw-style 7-step wizard with review gate.
  - Lane (manyforge-only | isaac-sim) x assistant (on | off) selection via
    flags or interactive prompts.
  - Nine named scenarios including Isaac+AI
    (`isaac-ur10e-light-scene-assistant`) and the
    `ur5-simple-pick-place` 3-step test fixture. Old short names
    (`pick-place`, `ur10e`, `shape-pick`, `vision-pose`,
    `assistant-authoring`, `isaac-light`, `isaac-assistant`) still resolve via
    an alias table with a one-time deprecation warning per launch.
  - Concern-organised lib modules under `scripts/lib/`.
  - Seven `scripts/demo-*.sh` collapsed to thin shims.
  - Idempotent re-runs against partial state via lane-aware
    `expected_port_owner`.

### Changed

- **Real-robot candidate and observed-state authority**: approved Robot Control
  candidates now carry the same TCP and per-joint dynamics caps through
  preview, approval recheck, and execution. ROS-backed physical execution
  requires a fresh measured endpoint before accepting controller success, and
  terminal/idle scene projection continues following measured robot state with
  truthful source age while preserving execution metadata. The catalog is
  `0.5.0`; in-tree programs were migrated to that exact version.
- **Real-Lite6 lifecycle progress remains observable during bounded vendor
  operations**: lifecycle primitives and command-gate renewals now run on
  separate serialized NRT workers, provider status/authority/mutation
  callbacks use independent groups, and Composer status reads no longer wait
  behind authority-session transport I/O. Late or post-deadline primitive
  completions are audited without mutating a replaced transaction.
- **Real-Lite6 owner liveness is independent from robot telemetry
  freshness**: a transient stale robot report still fences motion immediately
  but no longer misclassifies an advancing, identity-valid ROS owner as dead
  or revokes its authority session. Owner-publication delivery uses the
  generated cell heartbeat budget. Robot-observation delivery separately uses
  the generated critical-progress budget, capped by the producer's 1000 ms
  observation lease, so ordinary 400 ms xArm report gaps do not become false
  re-arm events. Generic admission publication retains its independent 250 ms
  lease, while the internal xArm write gate now follows the producer's 1000 ms
  observation lease; neither can outlive fresh robot state. Stalled owner
  publication, genuinely stale robot observations, and expired
  lifecycle-command deadlines remain fail-closed.
- **Real-Lite6 supervised transport loss is terminal and fail-closed**:
  generated deployments retain the 250 ms command-admission lease and add a
  2000 ms report/control-loss timeout. Prolonged stale reports or failed
  control reads require a fresh controller-manager process; reconnecting a
  cable cannot silently reuse or re-arm the stale SDK session.
- **Composer editor chrome restructured (industrial-HMI pass)**: the
  full-width bottom bar is replaced by a slim top header (program name,
  passive applied/saved status dots, Save/Save As/Load as uniform icon
  buttons with instant tooltips, Discard/Revert/Apply with Apply as the
  single accent), a floating view-options pill on the graph canvas, and a
  pendant-style transport pill (Run/Stop/Reset + velocity) docked
  bottom-center of the 3D viewer — width-stable across state changes, color
  reserved for state (Run green only when armable, Stop the only red
  control, Reset amber when it would discard live cycle state). Node
  palette drag previews are node-sized, link handles are larger, node
  category colors are richer, and viewer side panels scroll instead of
  covering the transport controls.
- **Launcher forwards frontend dev-build env vars**
  (`MANYFORGE_FRONTEND_SOURCE_MODE`, `MANYFORGE_FRONTEND_FORCE_REBUILD`)
  into both lane containers — previously a worktree dev build requested at
  the launcher silently fell back to committed HEAD inside the container.
- **Native viewer is the sole render path**: `hmiAvailable`/`hmi_available`
  renamed to `viewerAvailable` across Composer models, routes, and frontend;
  the `hmi_snapshot` node image source is now `viewer_snapshot` (node catalog
  `0.2.0`). The VLM snapshot broker fails closed when no browser client is
  connected.
- **Simulator reset resumes play by default**: for commanded-sim deployments
  the reset flow re-asserts `playing` after readiness and reopens command
  authority only after play is restored (`simulation_control.reset.
  resume_play_after_reset`, default `true`; explicit opt-out for deployments
  that deliberately operate paused). Fixes the paused-simulator lockout after
  a looping program's trailing reset.
- **`before_planning` pose-source latch widened**: every enabled detached
  object bound with the policy is refreshed at each planning latch (not only
  objects referenced by the move being planned), because planning
  collision-checks the whole scene; missing or stale observations fail the
  latch closed instead of planning against a phantom pose.
- **Legacy mux/plugin provider quarantined**: `configure-manyforge-provider.sh`
  and related mux paths refuse to run unless
  `MANYFORGE_ENABLE_LEGACY_MUX_PROVIDER=true`; the assistant-provider bridge
  lanes are the only default path.
- **Hot-path performance hardening**: the ros2_control execution monitor uses
  condition-variable waits instead of polling sleeps (sub-10 ms stop/cancel
  reaction), pybind execution surfaces release the GIL, and hot-path
  diagnostics are structured and rate-limited.
- Clarified contributor and LLM-agent guidance: ManyForge implementation work
  is spec-driven by the maintainer's private specifications, and development
  without them is limited to bounded fixes/proposals until maintainer audit.
- **RoboPlan scene-lock contention narrowed**: the speed-validation loop in
  `RoboPlanPlanningContext::validate_trajectory` now acquires the scene mutex
  once across all waypoints instead of per-iteration. Full FK/IK parallelism
  with planning remains blocked on RoboPlan 0.3.0 exposing a thread-local
  Pinocchio `Data` view.
- `RecoveryTrigger` enum aligned with the canonical taxonomy: `EXECUTE_TIMEOUT` and `POSTCONDITION_FAILED` added. The legacy
  `TIMEOUT`/`NODE_FAILURE` aliases were subsequently removed entirely (see
  Removed); persisted traces carry trigger strings outward only and are never
  parsed back into the enum.
- Cycle-manager state-machine documentation now shows
  the real five-state model (`IDLE/RUNNING/STOPPED/INTERRUPT_HANDLER/`
  `DIRECT_CONTROL`) instead of the legacy three-state diagram.
- `manyforge_ros_bringup`: license declaration changed from `Proprietary` to
  `Apache-2.0`; maintainer email updated.
- Composer monitor popup (`RuntimeStatusOverlay`) is now visible on every
  launcher invocation; rows adapt to the profile detected from the deployment
  YAML.

### Removed

- **Legacy Viser/HMI stack**: `manyforge_hmi/`, `ViserPanel`, the `viser`
  dependency, launcher/compose wiring, and the HMI test lane are deleted; the
  native Composer viewer owns the operator and assistant-visible render
  surface.
- **`SkillDefinition.expands_to` compatibility alias** removed from live
  REST/MCP assistant surfaces (canonical `body`/`expandsTo` contract only).
- **`RecoveryTrigger.TIMEOUT` / `RecoveryTrigger.NODE_FAILURE`** deprecated
  aliases removed; the parser rejects the legacy strings.
- **MCP intervention surface**: `manyforge_intervention` execute action no
  longer accepts `trigger_reason="manual_request"`. The MCP allowlist now
  mirrors `RecoveryTrigger.value` exactly; `manual_request` is a
  `session_kind` concept (carried automatically by `manual_intervention`
  sessions) and not a recovery trigger. **Migration**:
  external MCP clients that explicitly passed `trigger_reason="manual_request"`
  should omit the field (the default for `manual_intervention` is unchanged)
  or pass a canonical recovery-trigger value when starting a
  `delegated_recovery` session.

### Contract changes before first tag

- **Cycle Stop now halts preparation-phase executions**: `cycle.stop()`
  previously paused the kernel only when it was already `EXECUTING`; a stop
  landing during `PLANNING`/`VALIDATING` left the async worker free to
  dispatch the motion after the cycle had reported stopped (observed live:
  the arm moved for ~11 s post-Stop). Preparation-phase executions are now
  stopped outright (Run-from-STOPPED replans from fresh state, so nothing
  is lost) and the preparation→executing race is closed with a bounded
  re-check.
- `TrajectoryCache` revision-less `store`/`lookup` overloads are removed:
  every stored trajectory must declare the collision-world revision it was
  validated against; planning/execution hits use `lookup_with_revision`,
  existence probes use `contains`, and the explicitly named
  `peek_unvalidated` serves observability/debug reads only.
- Collision-validation rejections no longer pay a duplicate legacy
  collision-compare query: the `legacy_collision_compare_*` diagnostic keys
  are gated behind `ExecutionKernelConfig::
  enable_legacy_collision_compare_diagnostics` (default off).
- The execution digest promotes classified `reason_code` tokens (including
  the new gripper classes) to the top-level `errorCode`, and external
  diagnostics surfaces now latch faults from any non-`running` digest state —
  tree-terminal failures resting in `idle` are no longer invisible to
  `/diagnostics` and the medkit adapter.
- `ExecutionKernel::execute()` now rejects with `kErrorInvalidRequest`
  (details: `reason_code=intervention_required`) while the kernel is in
  `kInterventionRequired`. The previous implicit clearing of intervention by
  re-issuing `execute()` is removed to preserve the operator-intervention
  audit boundary. Callers must now call
  `acknowledge_intervention(principal_id, reason)` before re-running. Cycle
  manager and Composer Run route already do this transparently when the
  leftover state is execution-local.

### Tests and qualification

- Added C++ lifecycle, streaming, scheduler, ROS soft-stop, and soak bounds
  regression coverage.
- Added Composer frontend tests for command authority, async-store stale
  response handling, direct-control observability, and bounded polling surfaces.
- Added backend tests for URDF/gripper visualization routes and Composer
  dependency coverage.

### Repository hygiene

- Added LICENSE (Apache 2.0) + NOTICE (third-party attribution).
- Added top-level VERSION file as the version source of truth.
- Synchronised version `0.1.0` across all declaration sites
  (`CMakeLists.txt`, `pyproject.toml`, `package.xml`, `setup.py`,
  `package.json`, frontend lockfile).
- Added CHANGELOG.md, ROADMAP.md, CONTRIBUTING.md, SECURITY.md.
- Added GitHub PR + issue templates.
- Added CI workflows: Python tests, frontend build, bash syntax, private-spec
  boundary, version sync (in addition to the existing cpp-tsan lane).
- Composer package metadata now declares the URDF/mesh parsing dependencies
  used by the native viewer and gripper-limit validation path.
- AGENTS.md and README updated with the new `dev`-branch workflow and a
  "For LLMs" entry point pointer.
