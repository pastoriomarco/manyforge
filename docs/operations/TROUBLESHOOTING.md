# Troubleshooting — Symptom → Cause → Diagnostic Step

Cross-cutting symptom-to-diagnostic-step matrix. From each row, jump to the
detailed section or runbook.

For where to look (logs, REST endpoints, container name), see
[`OBSERVABILITY.md`](OBSERVABILITY.md). REST paths below are on the Composer
API, `http://127.0.0.1:9020`.

## Quick symptom matrix

| Symptom | Most likely cause class | First diagnostic step |
| --- | --- | --- |
| `./scripts/compose-dev.sh pull` fails | No image published for the version in the checkout's `VERSION`, `ghcr.io` unreachable, Docker daemon down | Check `cat VERSION` and the network; build the image instead with `./scripts/compose-dev.sh build` ([Fall back](DEVELOPMENT_WORKBENCH.md#fall-back)) |
| `./scripts/compose-dev.sh start` fails | Image missing (`Development image is unavailable`: run `pull` or `build`), port occupied, Docker daemon down, no network for the first start's npm packages | Read the start output; see the [workbench troubleshooting table](DEVELOPMENT_WORKBENCH.md#operation-and-troubleshooting) |
| Operator-mode start refused with `built Composer frontend is not a regular file` | The frontend that Composer serves on port 9000 was not built | Run the build step or pass `--composer-static-dir`; see the [workbench troubleshooting table](DEVELOPMENT_WORKBENCH.md#operation-and-troubleshooting) |
| `start` refused with `ManyForge is running`, or `./manyforge run` with `A development workbench is running` | ManyForge (`./manyforge run`, container `manyforge`) and the development workbench never run at the same time | Stop the named container's launcher (`./manyforge stop` or `./scripts/compose-dev.sh stop`), then start the other |
| `start` refuses the site settings | Relative path, missing file, unknown field, bad folder or address | See [§Site file errors](#site-file-errors) below |
| `start` fails with `disk_space_below_floor` | The disk that holds ManyForge's runtime state has less free space than ManyForge needs, or no free inodes | Free the amount the message names on that disk; see [Disk limits](DEVELOPMENT_WORKBENCH.md#disk-limits) |
| `start` succeeds but Execute is disabled | A component not enabled, in fault or offline; the cell latched | Read Execute's tooltip, or `GET /api/program/readiness` and `GET /api/cell/latch`; Execute offers **Activate and execute** when components only need Prepare/Enable |
| Start takes long or never reports ready | The first start on an image compiles the C++ programs before the workbench container starts (build output on the `start` console); container died | Read the `start` console, then `docker logs --tail 200 manyforge-development-workbench`; lower `MANYFORGE_DEV_BUILD_JOBS` if compilation exhausts memory |
| Tree runs but nothing moves | Motion groups still held (press **Run**), pending recovery offer, active alarm | See [`STACK_SETUP.md`](STACK_SETUP.md) §Troubleshooting |
| Alarm remains after Isaac/provider returns | Condition returned but its activation still requires acknowledgement | Inspect `lifecycle_state` in `GET /api/execution/alarms`; acknowledge the returned activation |
| Retry/Resume/Reset only works on the second press | Stale recovery offer or a lifecycle command still pending; this is not expected UX | Save cycle status, alarm snapshot, and execution history; see [§Alarm and recovery behavior](#alarm-and-recovery-behavior) |
| Program node shows **Will stop exactly** or **Last blend was not possible** | The next move could not join the current path | Read the node's motion indicator tooltip and [Blend misses and Stop](#blend-misses-and-stop) |
| Prepare or Recover waits at **Awaiting camera**, or **Observe parts** reports no fresh capture | The camera's colour or depth stream is absent or stale | See [Camera and perception](#camera-and-perception) |
| Apply is slow, or `controller_manager` logs "Waiting for data on robot_description" | ROS discovery packets lost: host UDP buffers too small | `nstat -az UdpRcvbufErrors`; see [§Slow Apply](#slow-apply-waiting-for-robot_description) |
| Apply reports `component_process_stop_failed` | ManyForge could not confirm the component's process stopped | Inspect the fault details and see [Component process failed to stop](#component-process-failed-to-stop) |
| Reset fails with **Program cycle needs recovery**, cause `program_run_cleanup_failed` | The ended run's resources could not be released (the message names the cause); the Program cycle stays needing recovery and the cleanup is not retried by itself | Press Reset again: each Reset retries the cleanup once. If it keeps failing, save the logs and restart ManyForge |
| Motion refused with `validation_collision` | Stale pose source, scene drift, or genuine collision | See [§Collision rejection](#collision-rejection) below |
| Motion stopped with **Robot position feedback lost** (`runtime_monitor_observation_lost`) | The robot's measured joint states stopped arriving or became too old during motion, typically because the robot controller faulted or its connection dropped; nothing was detected in contact | Inspect the operation alarm in Runtime and its History entry; check the robot component's state and controller connection, then Recover the component |
| Motion stopped with **Collision checks stopped** (`runtime_monitor_checks_stopped`) | The robot's collision checks did not run in time during motion, typically because the controller computer was overloaded; nothing was detected in contact, and the robot's position feedback was still arriving | Inspect the operation alarm in Runtime and its History entry; check the load on the controller computer (other programs, a model being served), then Recover |
| Motion stopped with **A component fault stopped motion** (`component_fault`) | A component (robot, tool or I/O device, e.g. an I/O bank whose stream stopped) entered a fault while motion ran; every moving robot stopped with its fault Stop profile and the cell latched. The details name the component | Inspect the operation alarm in Runtime and its History entry; Recover the named component (the latch clears when every component is healthy and idle), then recover the stopped move as for **Robot position feedback lost** |
| A **Component fault** alarm is listed (`manyforge.runtime.component_fault`) | A component's state shows a fault; the alarm's headline is the fault's own text. One alarm per component (simulators have none); it is Resolved when the fault ends and stays listed until acknowledged. While the cell is latched it is shown inside the latch item | Read the fault on the component and use the action it names; acknowledging the alarm clears nothing and gates nothing |
| AI tab disabled or chat request fails | No AI assistant or `ai_model` component, one of them not enabled, a Program run exists, model server down or still loading, wrong model name (HTTP 404), token variable unset, slow model (timeout) | See [§AI assistant](#ai-assistant) below |
| Isaac robot shows **Simulation not playing**; the run holds with "Waiting for Run on <node>: Simulation not playing" | Simulation paused or stopped, or the workbench can't reach Isaac (DDS) | See [§Simulation not playing](#simulation-not-playing) below |
| Isaac moves abort with `aborted_path_tolerance` ("State tolerances failed for joint …") although the plan is slow | Isaac runs slower than real time (overloaded host); the arm controller runs on wall-clock time | See [§Isaac slower than real time](#isaac-slower-than-real-time) |
| Isaac arm stays not prepared or offline | Controller not active, DDS isolation | See [§Isaac controller discovery failing](#isaac-controller-discovery-failing) below |
| Simulator unavailable ("The simulator doesn't answer") and no Isaac joint-state feedback, although Isaac Sim is running | Isaac's ROS 2 bridge did not start (Isaac log: `ROS2 Bridge startup failed`), or Isaac uses a different middleware or domain than the workbench | Start Isaac Sim with the [ROS environment](STACK_SETUP.md#isaac-sim-ros-environment), including `LD_LIBRARY_PATH` |
| Real robot controller won't prepare; members show offline with `owner_unavailable` | Robot unreachable, wrong address key, site file not set | See [§Real robot does not connect](#real-robot-does-not-connect) below |
| Robot controller e-stop with C2, before or after release | Normal: the controller keeps the error until it is cleared; it gates motion only | See [§Error left after an e-stop](#error-left-after-an-e-stop) below |
| The controller process aborts with exit code -6 during shutdown | A race in rclcpp 32.0.x | See [Component process crashes on shutdown](#component-process-crashes-on-shutdown) |
| Everything (components, Manager, Program state) goes stale for seconds at once on a Jetson | The Orin lost an NVMe completion interrupt (kernel waits 30 s) | See [§Everything goes stale for seconds at a time](#everything-goes-stale-for-seconds-at-a-time-jetson-nvme-stalls) below |
| Load, Apply or Revert refused with **Manager data too large to send** (`manager_status_section_oversized`); the Manager tile is offline with the same reason | The active cell's Manager data (cell graph, runtime units, Apply records) is larger than the Manager's status frame of 409,600 bytes, the limit a default host's socket allows. Such a cell cannot be loaded; the example cells use less than a quarter of it | Save the logs and report it with the Scenario |
| A real robot faults with **Connection lost** now and then and recovers by itself | The robot's messages were late: another large transfer on the same network interface, or the network adapter reset itself (`journalctl -k` shows link messages at that time) | Give the robot its own network interface, and don't copy large files over the robot's interface while it is in use; then **Recover** the component |
| An I/O device faults with **Every sender of this I/O device's inputs has gone** (`io_device_senders_gone`) | The process publishing its inputs (PLC bridge, ROS I/O node) stopped or left the network | See [§I/O device senders gone](#io-device-senders-gone) below |
| An I/O bank faults with **Device stopped reporting** (`fault_stream_stale`), or with the reason `cycle_stopped` | The bank's state stopped arriving (bridge or PLC down, DDS), or arrives with a frozen `cycle` (the PLC program stopped) | See [§I/O bank stream stale](#io-bank-stream-stale) below |
| Output writes fail with `io_output_not_applied`, and `io_anomaly.<id>.wrong_io_seq_number` grows | Commands lost or reordered between ManyForge and the PLC; the PLC rejected the numbers that followed | See [§I/O commands rejected](#io-commands-rejected) below |
| Outputs keep reading back another value (`output_externally_set`, `io_output_externally_set`) | The site's logic, an interlock or another client sets the output after ManyForge's write | See [§Outputs changed outside ManyForge](#outputs-changed-outside-manyforge) below |
| An output write ends unknown (`io_output_acceptance_unknown`) | The device's stream went stale, it restarted, its link was lost, or (xArm) the controller did not answer: whether the write took effect can't be known; it is never resent | Check the output's read-back before relying on it; fix the stream or link as for a stale stream |
| Composer scene mesh shows `missing` / `parse_failed` / `outside_allowed_roots` | Path resolution mismatch / malformed OBJ / allowlist | See [`ISAAC_SCENE_AUTHORING.md`](ISAAC_SCENE_AUTHORING.md) §Troubleshooting table |

## Detailed flows

### Alarm and recovery behavior

Use these three surfaces together:

1. `GET /api/execution/alarms` — current conditions, lifecycle state, source
   quality, and acknowledgement identity.
1. `GET /api/cycle/status` — current `recovery_offer`, including exact action
   ids/revisions and whether confirmation or reset is required.
1. `GET /api/execution/history` — the latest 32 condition, alarm, recovery,
   and lifecycle events (page further with `before_sequence`).

An alarm's `lifecycle_state` is one of:

- `active_unacknowledged`: cause is present and operator attention is pending.
- `active_acknowledged`: operator saw it, but the cause remains active.
- `returned_unacknowledged`: the source proved return-to-normal; the occurrence
  still needs acknowledgement.
- `returned_acknowledged`: complete history; no current attention popup.

Stopping Isaac or another required provider after initialization sets a
provider-unavailable condition. Restarting a healthy stream returns the
condition, but does not acknowledge it for the operator.

One operator press should be sufficient for an enabled action. A stale request
is rejected without side effects. If the same action requires a second press,
capture both request responses plus the three surfaces above.
`acknowledge_and_continue` is a non-moving action that leaves the cycle held,
so a separate later Run/Resume press is required to plan and move.

For an eligible clean collision Stop, the Program runtime can show an automatic
retry with the failed attempt, cause and attempt count. The configured
`automatic_retries` and `automatic_retry_delay_s` govern those attempts.
After the budget is spent, follow the run's current recovery offer. A fault
or uncertain Stop requires the recovery indicated by the runtime. Check
[Collision rules](../authoring/COLLISION_RULES.md) before changing an
authoring setting.

### Blend misses and Stop

The node's tooltip names the reason for an exact stop or a missed blend,
such as a joined path in collision, a late speed change, a controller
refusal or no following motion to blend into. For a joined path that could
not be made, it and the History record name the failing check (TCP speed,
distance from the line or rotation from it), the part of the path (before
the corner, the corner, after it) and the measured and allowed values. The current move can end at its exact target and the Program can
plan the following move normally. Use the actual motion state before
releasing or restarting motion. If Apply reports
`blend_stop_setup_incompatible`, check the configured Stop profiles and
the node's blend zone. A literal zero requests an exact stop at that node.
If it reports `blend_scheduled_replacement_unavailable`, the configured
execution lane cannot schedule the replacement motion. See
[Stop profiles](STOP_PROFILES.md).

### Camera and perception

- **Awaiting camera** during Prepare or Recover. Check the camera selected
  by perception, the colour and depth streams, and the camera info. Stop
  ends the pending wait.
- **No fresh capture** during Observe parts (`NO_FRESH_CAPTURE`, provider
  reason 5). Check that frames are still arriving with current timestamps.
  The perception component stays available. Restore the stream, then retry
  the observation using the Program's offered recovery.
- **Pose not in cell frame** (`pose_not_in_cell_frame`). Check the
  configured camera optical frame and its transform to the cell at the
  capture timestamp.
- **Invalid perception configuration**, **provider exited**, or
  **provider not answering**. Check the component fault and provider output
  for the configuration or process failure. Correct the cause and use
  **Recover** to restart the provider.
- **Hand-eye unavailable**. Check the camera's session state. If launcher
  output reports that the calibration image was unavailable, check the
  host's Docker and registry access and restart normally to provision it.
  Use **End hand-eye calibration** to cancel a start still waiting for the
  service.

See [Bin picking](../authoring/BIN_PICKING.md) for configuration and
[Guided hand-eye calibration](MANYFORGE_OPERATOR_RUNBOOK.md#guided-hand-eye-calibration)
for the operator workflow.

### Component process failed to stop

`component_process_stop_failed` stays latched on the component. Read its
fault details and correct the cause before choosing **Recover**, which
retries the stop of the retained process. If this happened during Apply,
the installed configuration remains in place. Components already retired
may show **Not prepared**. Check those states before retrying Apply or
running a Program.

### Collision rejection

ManyForge prepares collision meshes before publishing an updated collision
world. If you see `projection_state_uncertain` with reason
`native_projection_collision_world_build_failed`, inspect the underlying
cause for the affected mesh. Check its path, format and availability to
the workbench before retrying Apply.


**Symptom**: a motion is refused with the typed code `validation_collision`.
The same code also covers cancellation or an inconclusive fail-closed query;
use the message and `details` to distinguish them. Collision details include
the colliding pair and body ids when available. `details.classification:
clearance` means the trajectory passes closer than that pair's clearance
without touching it (`signed_clearance_m`); `details.collision_rule_id` names the
collision rule the clearance comes from. The planner retries a detour first.
A goal (or start) inside the clearance is refused by the planner
(`planning_failed`, `native_goal_state_collision`, `classification:
clearance`). For deliberate close work, give that motion node its own
clearance (the node's **Collision rules**, **Everything else: clearance**)
or set one in Robot Control's Advanced settings, or lower the clearance of
the Deployment's first collision rule. A move that must touch an object
needs a contact rule; one that overlaps deeper than its rule allows is
refused with `contact_penetration_exceeded`
([Collision rules](../authoring/COLLISION_RULES.md)).

**Where to look**:

1. Runtime/history in Composer, or `GET /api/execution/history` — the
   refusal event and its details.
1. `GET /api/scene` — the backend-authoritative scene the planner used.
   **First place to look on the Isaac lane**: a stale Isaac pose can drive a
   rejection even when the viewer looks correct. Enable **Measured state
   ghosts** in the viewer to compare observed and planning poses.

**Common causes**:

- Stale pose source after a scene edit (Isaac lane especially). Check the
  object's `apply_policy` in the Deployment's `policies.scene_pose_sources`
  (see [`ISAAC_SCENE_AUTHORING.md`](ISAAC_SCENE_AUTHORING.md) §4).
- Genuine collision the operator did not anticipate.

### AI assistant

**Symptom**: the AI tab is disabled; its tooltip says why ("Add an Assistant
component", "A Program run exists: …", "Assistant faulted: Recover it",
"Assistant is prepared: Enable it", "AI model `<id>` is …").

**Cause and step**: the tab needs an Applied Deployment with an AI assistant
component and the `ai_model` component it names, both enabled, and no Program
run (a paused or held run counts). Check `GET /api/assistant/modes`
(`assistant_component_id` and `ai_model_component_id` are set) and
`GET /api/components`. Add the components and Apply
([cookbook §2](ASSISTANT_E2E_COOKBOOK.md#2-add-the-ai-model-and-assistant-components-to-the-deployment)),
Enable them, or Stop or finish the run. A faulted assistant (its host or
bridge exited, `fault_process_exited`) blocks Execute like any component
fault: Recover, then Enable. The tab uses the Applied model: a model changed
only in the Deployment Draft shows a warning until Apply.

**Symptom**: a request fails with `upstream_unavailable` (model not reachable).

**Cause and step**: the model server is down, still loading, or `base_url` is
wrong. Run `curl -fsS {base_url}/models` on the ManyForge host; the workbench
uses host networking, so `127.0.0.1` means that host. A large model can take
several minutes before `/models` answers. The component's `endpoint` stream
is stale meanwhile (a warning, not a fault); its log names the reason
(`ai_model_unreachable`, `ai_model_not_served`, `ai_model_token_unavailable`).

**Symptom**: `upstream_http_error` with HTTP 404.

**Cause and step**: the server does not serve the component's `model` name.
Compare `curl {base_url}/models` with the component's Model field; set the
server's served name (vLLM `--served-model-name`, llama.cpp `--alias`) or
change Model and Apply. HTTP 401/403: the token variable is wrong or missing;
HTTP 400: the server refused the request (check its tool-call parser and its
log).

**Symptom**: `ai_model_token_unavailable`.

**Cause and step**: `api_key_env` names a `MANYFORGE_AI_*` variable that was
not exported when the workbench started. Export it on the host and restart the
workbench; nothing was sent to the server.

**Symptom**: `upstream_timeout` or `assistant_timeout`.

**Cause and step**: one model call exceeded the profile's `default_timeout_s`
(`upstream_timeout`), or the whole request exceeded 180 s (`assistant_timeout`).
Check the server's load and decode speed, retry once it is ready, and split
large requests ("first add the sequence, then its children").

**Symptom**: a tool call shows `regenerationFailed` (for example
`upstream_http_error` or `truncated`).

**Cause and step**: the constrained repair of an invalid edit failed, for
example because the server refused the JSON Schema grammar. Nothing else is
affected: the original error went back to the model, and the request
continues. If it happens on every repair, the server lacks a compatible
structured-output backend.

**Symptom**: the reply is marked **needs your answer** and lists repeated
attempts.

**Cause and step**: stuck-loop recovery stopped the request after the same
tool failed the same way (or repeated the same edit) five times. Rephrase the
request, name the node or object, or ask for a smaller step.

**Symptom**: `assistant_callback_timeout`.

**Cause and step**: Composer did not confirm a Draft edit in time, so its
effect is unknown. Inspect the Draft before retrying.

All codes: [`ASSISTANT_E2E_COOKBOOK.md`](ASSISTANT_E2E_COOKBOOK.md) §"Failure codes".

### Isaac slower than real time

**Symptom**: Isaac moves abort with `aborted_path_tolerance`; the controller
log shows "State tolerances failed for joint N … Position Tolerance: 0.2". The
same move succeeds at other times.

**Cause**: the Isaac lane's trajectory controller follows wall-clock time,
while the simulated arm moves at simulation speed. When Isaac runs below real
time (for example on a host busy with builds), every joint falls behind the
plan in the same proportion until one passes the 0.2 rad path tolerance.

**Steps**: keep Isaac at about real time: don't run heavy builds on the Isaac
host while it drives a Program, and check Isaac's real-time factor in its
status. Raising the tolerance does not help; a slow simulation still trips.

### Isaac controller discovery failing

**Symptom**: on an Isaac Scenario (for example
`examples/sim_ur10e_pick_and_place.scenario`), the arm component stays not
prepared or offline after Load.

**Where to look**:

1. `./scripts/compose-dev.sh status` — readiness and
   `unavailable_reasons` of the current Scenario.
1. Composer's Components page, or `GET /api/components`.
1. `docker logs --tail 200 manyforge-development-workbench` (`./manyforge
   logs --tail 200` with `./manyforge run`).

**ROS graph checks**, run inside the workbench container (the image entrypoint
sources ROS):

```bash
W=manyforge-development-workbench   # ./manyforge run: W=manyforge
# The cell's own ROS settings of this session (middleware, domain, discovery):
ros() { docker exec $W docker-entrypoint.ros-jazzy-full.sh bash -c \
  '. /tmp/manyforge-state/current/ros-discovery/cell.env.sh && exec "$@"' ros "$@"; }
ros ros2 topic list
ros ros2 node list | grep controller_manager
ros ros2 control list_controllers -c /manyforge/<component>/controller_manager_g<N>
ros ros2 action list
```

Each start of a component's controller launch (an Apply that starts or
restarts it, a driver restart) runs its controller manager under a name of its
own, `/manyforge/<component>/controller_manager_g<N>`, N counting the
component's starts since the execution host started. The current name is in
the execution host's log: `manyforge_controller_launch_start ...
controller_manager=...`. A manager that ended abruptly can still be listed by
`ros2 node list` for a while (until its DDS lease expires); the highest N is
the running one.

**Common causes**:

- ROS discovery isolation: a different middleware or domain in Isaac Sim and
  in the cell (start-up line `ROS: ...`, `status`, **ROS network** in the
  run information **i** next to **Reset**), or the
  cell's `ros.discovery` is `this_host` (or `listed_hosts` without the Isaac
  host, or without its peer kit sourced there) while Isaac runs on another
  host
  ([ROS middleware and discovery](DEVELOPMENT_WORKBENCH.md#ros-and-dds)).
- The Isaac scene does not publish the joint-state topic named in the
  Deployment (for the UR10e example, `/isaac_joint_states`), or its ROS 2
  bridge is not enabled.

### Slow Apply: "Waiting for data on robot_description"

**Symptom**: now and then an Apply takes about a second longer, and the
component's `controller_manager` log says `Waiting for data on robot_description`
although the description is published.

**Likely cause** (consistent with the evidence, not proven): with Fast DDS, a
starting component's discovery burst overflows the host's UDP receive buffer
(Linux default `net.core.rmem_max` 212992); the lost endpoint-discovery sample
is re-sent on Fast DDS's 1 s heartbeat, which fits a wait of about 1.1 s. The
start-up `ROS:` line notes "Host UDP buffers are small".

**Check**: `nstat -az UdpRcvbufErrors` on the host, before and after a few Applies;
a count that grows while components start fits it (it counts the whole host). `sysctl net.core.rmem_max net.core.wmem_max` shows
the limits.

**Fix**: raise the limits on the host
([Host UDP buffers](DEVELOPMENT_WORKBENCH.md#host-udp-buffers)), then `stop` and
`start` the cell.

### Site file errors

`./scripts/compose-dev.sh start` reads `MANYFORGE_DEV_SITE_SETTINGS`
(`./manyforge run`: `MANYFORGE_SITE_SETTINGS`) and stops with a message
(exit 64) before it starts anything:

| Message | Fix |
| --- | --- |
| `Development site settings must be an absolute path` | Export the absolute host path, e.g. `export MANYFORGE_DEV_SITE_SETTINGS=$HOME/manyforge.site.json`. |
| `Development site settings file is unavailable: <path>` | The file doesn't exist at that path on the host. |
| `project_folder_invalid: site settings file must be JSON: …` | Fix the JSON syntax. |
| `project_folder_invalid: site settings schema must be manyforge.site.v4, v3, v2 or v1` | Add `"schema": "manyforge.site.v4"`. |
| `project_folder_invalid: site settings <member> needs schema manyforge.site.v2: …` | A `manyforge.site.v1` file has a disk limit or `core_dumps`: change the first line's schema to `manyforge.site.v2`. |
| `project_folder_invalid: site settings <member> must be an integer from … to …` | Fix the disk limit; see [Site settings](DEVELOPMENT_WORKBENCH.md#site-settings). |
| `project_folder_invalid: site settings has unknown fields: …` | Only `schema`, `device_addresses`, `project_folders`, `model_folders`, `disk_always_free_bytes`, `disk_machine_minimum_bytes`, `core_dumps`, `client_origins` and `ros` are accepted. A former `ros_discovery` section becomes `"ros": {"discovery": "listed_hosts", "hosts": [...], "interface": "..."}` in a `manyforge.site.v4` file. |
| `{"code":"site_settings_ros_discovery_invalid", … "path":"ros.<member>" …}` | The `ros` section is wrong at that member, a listed host does not resolve, or the interface has no address for it; see [ROS middleware and discovery](DEVELOPMENT_WORKBENCH.md#ros-and-dds). |
| `project_folder_invalid: site settings core_dumps must be an object with exactly enabled (true or false) and max_bytes` / `… core_dumps.max_bytes must be an integer from 1 to …` | Write `"core_dumps": {"enabled": true, "max_bytes": 1073741824}` (or `"enabled": false`); see [Site settings](DEVELOPMENT_WORKBENCH.md#site-settings). |
| `<variable> is no longer read: set <member> in the site settings file …` | Unset `MANYFORGE_LOG_EVIDENCE_MIN_FREE_BYTES`; put the value in the named site settings member. |
| `model_folder_invalid` or an error naming `model_folders` | In your v4 site settings, list each existing model directory once by absolute host path. Check that the Scenario points to a readable file inside it. See [Model folders](DEVELOPMENT_WORKBENCH.md#model-folders). |
| `MANYFORGE_DEV_MODEL_ROOTS is no longer read` | Move the paths into the `model_folders` array, unset the variable and restart. |
| `project_folder_invalid: project folder must be an existing absolute directory: …` | Create the folder, fix the path, or remove it from `project_folders`. |
| `project_folder_invalid: project_folders repeats …` / `unsupported project folder …` | List each folder once; paths can't contain `:` and folder names can't contain `,`. |

The Manager then validates the file once more at startup. A
`device_addresses` key must be a portable id (lower-case letters, digits, `.`,
`_`, `-`, starting with a lower-case letter) and each address a host name or IP address;
otherwise the Manager refuses to start and `start` ends with its log
(`site settings device_addresses.<key> must be a host name or IP address`).
After any change to the file, `stop` and `start` again: a running workbench
keeps the file it started with.

At Load or Apply, a Real component whose address can't be resolved is refused
with `site_settings_unavailable` (no site file configured) or
`site_device_address_ref_unknown` (the robot controller card's key is not in
`device_addresses`). A robot controller on the `real` lane needs an address
key, and only the `real` lane takes one.

### Simulation not playing

**Symptom**: on the Isaac lane, a robot or tool shows the reason
**Simulation not playing** and stale streams; a new motion or gripper command
is refused with `simulation_not_playing` and the run holds like after the
operator's Stop ("Waiting for Run"). This is never a fault and never latches
the cell; Enable, Activate and Execute stay available.

**Cause**: ManyForge sees no fresh samples from the simulator. Either the
simulation is paused or stopped, or the workbench does not reach Isaac at all.
If the simulator component itself is unreachable, it stays Offline with
`simulator_unreachable` and a warning; its state never latches the cell or
blocks Execute. Robot and tool health still follows their own reported states.

**Steps**:

1. Press Play in Isaac Sim, or let the Program play it with a **Set simulation
   state** node (`play`) before its first motion. The reason clears when the
   samples are fresh again; then press **Run** to continue the held node.
1. If the simulation is playing and the reason stays, check ROS: the same
   middleware and domain on both machines, and the cell's `ros.discovery`
   reaching the Isaac host (`listed_hosts` with it, then its peer kit sourced
   in Isaac's shell, or `ros_default`). A running workbench keeps its settings:
   `stop`, edit the site file, `start`.
1. Check that the topics arrive in the container:

   ```bash
   docker exec manyforge-development-workbench docker-entrypoint.ros-jazzy-full.sh bash -c \
     '. /tmp/manyforge-state/current/ros-discovery/cell.env.sh && ros2 topic list'
   ```

### Real robot does not connect

**Symptom**: the robot controller's Prepare fails with
`xarm_status_unavailable`, or the robot controller is in fault
`fault_communication`; its members show offline with `owner_unavailable`.

**Steps**: `ping` the robot's address from the ManyForge host; check that the
robot controller card's **Address (site settings key)** names a key in
`device_addresses`, that `MANYFORGE_SITE_SETTINGS` was exported before
`./manyforge run` (`MANYFORGE_DEV_SITE_SETTINGS` before
`./scripts/compose-dev.sh start`), and that the control box is on; then Prepare (or Recover) the robot
controller. The full table is in
[Real robot setup](REAL_ROBOT_SETUP.md#troubleshooting).

### Error left after an e-stop

**Symptom**: the robot controller shows an e-stop with vendor code C2 (the
control box emergency input) and **Controller status** shows the error, before or
after the e-stop is released.

**Cause**: normal. The xArm controller keeps an e-stop error until it is
cleared. An e-stop gates motion only: Load, Prepare and Disable still work,
and nothing is cleared until you ask for it.

**Steps**: release the e-stop, then either **Enable all** (it recovers the
robot controller first, clearing the error with the motors off, then
enables), **Recover and enable** the arm, or **Recover** the robot controller
then **Enable**. If the clear fails with `robot_error_not_cleared` or
`robot_estop_active`, the e-stop is still engaged. Enabling a member while its
robot controller still reports the e-stop is refused with `owner_estop_active`. Servo errors (C10–C17) are not cleared
by Recover: power-cycle the robot.

### Component process crashes on shutdown

`ros2_control_node` can abort with exit code -6 immediately after
"Shutting down the controller manager". The message
`ExecutorNotifyWaitable::is_ready: Internal error, got index out of range`
identifies a race in rclcpp 32.0.x during shutdown. ManyForge records no
fault for this shutdown error. The upstream fix is in rclcpp 33.1.0
([ros2/rclcpp #3174](https://github.com/ros2/rclcpp/pull/3174)). The next
start of the component's launch is not affected: its controller manager has
a name of its own (`controller_manager_g<N>`), so the crashed one, which can
stay on the ROS graph until its DDS lease expires, never receives its
requests.

### I/O device senders gone

**Symptom**: a generic I/O device (ROS bool or GPIO inputs, e.g. a PLC bridge)
shows a fault "Every sender of this I/O device's inputs has gone"
(`io_device_senders_gone`); while it is not enabled it shows offline with that
reason, and Prepare, Enable and Recover are refused with the same code.

**Cause**: every publisher of the device's input topics has left the ROS graph
after at least one had been seen since install. A device that is only quiet,
or never had a sender, is not a fault. (Optional: a budget on the device's
**Inputs** stream in Components also faults it when no message arrives in time,
as `fault_stream_stale`.)

**Steps**:

1. Restart or reconnect the sender (the PLC bridge or ROS I/O node); check with
   `ros2 topic info <input topic>` that a publisher is back.
1. Recover the device in Components, then Enable.

### I/O bank stream stale

**Symptom**: an I/O bank (`ros_io_bank`) faults with **Device stopped
reporting** (`fault_stream_stale`); motion stops. With the reason
`cycle_stopped` the samples still arrive but their `cycle` no longer grows.

**Cause**: ten state periods passed without a new sample: the bridge or the
PLC stopped, or DDS between them and ManyForge broke. `cycle_stopped`: the
PLC's state block runs but its program stopped counting `cycle`.

**Steps**:

1. Check the bridge and the PLC; `ros2 topic hz /<component_id>/io_bank/state`
   should show the bank's rate.
1. On a host shared with the bridge, run the bridge with
   `FASTDDS_BUILTIN_TRANSPORTS=UDPv4` ([I/O banks](../authoring/IO_BANKS.md#example-a-siemens-plc-through-roxsie)).
1. The fault ends when new samples arrive. Writes that were waiting ended
   `unknown`; check the outputs before relying on them, then recover the
   stopped motion as for any component fault.

### I/O commands rejected

**Symptom**: output writes of an I/O bank fail with `io_output_not_applied`;
the key `io_anomaly.<component_id>.wrong_io_seq_number` grows and History
shows `wrong_io_seq_number` records with the numbers expected and received.

**Cause**: the PLC applies commands only in their numbered order. A command
dropped or reordered on the way (the bridge keeps only the latest message, so
two commands within one PLC cycle can lose one) makes the PLC reject the
following ones until ManyForge sends the number it expects, which it does at
once.

**Steps**:

1. Raise the bank's `send_period_factor` (fewer commands per PLC cycle), or
   check the bridge's and the PLC's rates against `rate_hz`.
1. Check the link between ManyForge, the bridge and the PLC (load, DDS).
1. Where an occasional loss is acceptable, give the write nodes
   `automatic_retries`; the resend is the identical command and is applied
   once.

### Outputs changed outside ManyForge

**Symptom**: `io_anomaly.<component_id>.output_externally_set` grows; writes
with the reaction `fail_node` fail with `io_output_externally_set`.

**Cause**: after the device applied ManyForge's write, the output's read-back
showed another value: the site's logic, an interlock, a manual mode or another
client drove it. ManyForge reports what the device reads back and never
overrides it.

**Steps**:

1. Find what else drives the output (the PLC program, an HMI, another ROS
   client). On a PLC, the site's logic should drive the physical output from
   ManyForge's image and refuse an output it won't drive instead of holding
   it off ([I/O banks](../authoring/IO_BANKS.md#what-manyforge-expects-of-the-device)).
1. Choose the reaction: `record`, `alarm` or `fail_node`
   ([I/O in ManyForge](../reference/IO_ARCHITECTURE.md#reactions)).

### Everything goes stale for seconds at a time (Jetson NVMe stalls)

**Symptom**: on a Jetson host (seen on an Orin with an NVMe SSD),
components, the Manager and the Program state can go stale for several
seconds up to about 30 s; New or Load may be refused meanwhile
(`manager_projection_unavailable`). The host's kernel log shows
`nvme nvme0: I/O tag … timeout, completion polled`.

**Cause**: most likely a fault in how the Orin's PCIe controller delivers
interrupts, seen with SSDs of several makes; it is not a ManyForge fault. The
drive finishes the I/O, its completion interrupt is lost, and the kernel only
looks again after its 30 s I/O timeout. Every process waiting on that disk stalls, including the ManyForge
Manager, which writes its status files with a sync every 500 ms. A move already
sent to the controller keeps executing; ManyForge's supervision may be delayed
while it waits on the disk. The execution host's actions and
Stops never wait for its operation journal; during a stall its rows, and
History, appear late. A stall long enough to fill the journal's queue drops
records: the alarm "Operation records are being lost" shows, and History and
the previous-session report have gaps. The alarm
clears by itself when the journal writes again. History's own queue fills the same way: a cell
that records steadily (for example about 90 records/s) fills it in about
11 s, and ManyForge then halts operation because the disk is not taking
records (`historian_queue_overflow`).

**Steps**:

1. Confirm it: `journalctl -k | grep nvme` shows the `completion polled` lines
   at the times of the stalls, and in `/proc/interrupts` every `nvme0q…` row
   counts on CPU 0 only.
1. Keep JetPack current: NVIDIA has acknowledged the fault for JetPack 7.2 on
   Orin and is working on it
   ([NVIDIA forum](https://forums.developer.nvidia.com/t/nvme-timeout-completion-polled/380388)).
   Users there report that a kernel patch that routes these interrupts another
   way (GICv2m) ends the stalls; NVIDIA has not released it.
1. Don't expect a cure from the drive's power saving
   (`nvme_core.default_ps_max_latency_us=0`): stalls continued without it.
1. Until fixed, don't run a real robot on that host.

### Lite6 trocar FoundationPose stream is unstable or missing

Use [`ISAAC_LITE6_TROCAR_FOUNDATIONPOSE.md`](ISAAC_LITE6_TROCAR_FOUNDATIONPOSE.md)
as the primary runbook. The short diagnostic order is:

1. Confirm each participant's ROS settings: the ManyForge start-up line (or
   `status`) shows the intended discovery (plain ROS by default, or
   `listed hosts <isaac-sim-ip> on <interface>` for a restricted cell), not
   `manual` (no ROS variables in the shell that starts it). For a restricted
   cell, the Isaac Sim shell sourced the cell's current peer kit and the
   Isaac ROS container sourced
   `config/ros/isaac_lite6_trocar_foundationpose.env.sh`. In the Isaac Sim
   shell and the container:

   ```bash
   echo "$ROS_DOMAIN_ID $RMW_IMPLEMENTATION $ROS_AUTOMATIC_DISCOVERY_RANGE"
   echo "${ROS_STATIC_PEERS-} ${FASTDDS_DEFAULT_PROFILES_FILE-}"
   ```

   The domain and middleware must be the cell's everywhere.

1. Check low-payload graph info before subscribing to raw image topics:

   ```bash
   ros2 topic list --no-daemon --spin-time 20 -t | \
     grep -E 'image_rect|depth|camera_info|detections_output|/output'
   ros2 topic info --no-daemon --spin-time 20 -v /output
   ```

1. Echo `/output` with explicit type and QoS:

   ```bash
   ros2 topic echo /output vision_msgs/msg/Detection3DArray --once --timeout 120 \
     --qos-reliability reliable --qos-durability volatile
   ```

1. If ManyForge reports `tf_lookup_failed`, verify:

   ```bash
   ros2 run tf2_ros tf2_echo link_base camera_color_optical_frame
   ```

Known commissioning limitation: the Isaac ROS FoundationPose `/output` may
publish empty detection id/class, score `0.0`, and zero covariance. The trocar
deployment allows that only for the controlled single-trocar scene. Treat a
production cell with those quality fields still empty as unqualified.

## Where else troubleshooting lives

- [`DEVELOPMENT_WORKBENCH.md`](DEVELOPMENT_WORKBENCH.md)
  §"Operation and troubleshooting" — startup failures, port
  conflicts, slow first start, stale pages.
- [`STACK_SETUP.md`](STACK_SETUP.md) §"Troubleshooting" — tree not progressing,
  model selection ignored.
- [`REAL_ROBOT_SETUP.md`](REAL_ROBOT_SETUP.md) §"Troubleshooting" — xArm
  connection, faults and Enable failures.
- [`ISAAC_SCENE_AUTHORING.md`](ISAAC_SCENE_AUTHORING.md)
  §"Troubleshooting" — Isaac mesh inventory, transfer, parse, allowlist issues.
- [`ASSISTANT_E2E_COOKBOOK.md`](ASSISTANT_E2E_COOKBOOK.md) — AI assistant
  setup, checks and failure codes.

## Capturing a failure for later analysis

See [`OBSERVABILITY.md`](OBSERVABILITY.md) §"Capturing a bug report"
for the full capture recipe. The minimum bundle:

```bash
RUN_ID=<program_run_id from Runtime/history>
START=<application_start_id of that run: 16 hex characters>
API=http://127.0.0.1:9020
curl -s "$API/api/debug/export?run_id=${RUN_ID}&application_start_id=${START}" > debug-export.json
curl -s "$API/api/execution/history?program_run_id=${RUN_ID}&application_start_id=${START}" > history.json
curl -s "$API/api/execution/alarms" > alarms.json
curl -s "$API/api/cycle/status" > cycle-status.json
docker logs --timestamps --tail 2000 manyforge-development-workbench > workbench.log   # ./manyforge run: container manyforge
./scripts/compose-dev.sh collect --list   # ./manyforge collect --list: one line per run, with its start id
./scripts/compose-dev.sh collect --start ${START}   # ./manyforge collect --start ${START}
```

Attach also the start command (`./scripts/compose-dev.sh start --project …`)
and the `./scripts/compose-dev.sh status` output.

### Debug information for a crash

The prebuilt image (`./manyforge run`) ships its programs **without debug
information**, to keep the download small (about 0.15 GB on top of the ROS
image instead of about 2.4 GB). They keep their symbols, so a crash backtrace
from it still names the functions, but not the source files and lines.

For a backtrace with files and lines, run the same version from a source
checkout ([install option 2](DEVELOPMENT_WORKBENCH.md#install)): it builds
the same programs with the same flags and keeps the debug information.

```bash
git clone --branch v<VERSION> https://github.com/pastoriomarco/manyforge.git
cd manyforge
./scripts/compose-dev.sh pull
./scripts/compose-dev.sh start --project <your Scenario folder>
```

Stop `./manyforge` first (`./manyforge stop`): the two don't run at the same
time. Then reproduce the crash and capture it as above, with the log of the
container `manyforge-development-workbench`.
