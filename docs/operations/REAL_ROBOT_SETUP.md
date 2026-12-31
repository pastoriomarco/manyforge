# Real robot setup

How to connect ManyForge to a real UFACTORY xArm-family robot (xArm 5/6/7,
Lite 6, UF850) and run a first attended session. Lite 6 is the model measured
on hardware. Physical execution is unqualified. The adapter's own
reference is the [xArm vendor page](../../manyforge_xarm_control/vendor/README.md).

## Prerequisites

- **Controller on and on the LAN.** The robot's control box is powered and
  reachable from the host that runs ManyForge (the workbench container uses
  the host network). Check from that host: `ping 192.168.1.31` (your robot's
  address).
- **Host UDP buffers raised.** `net.core.rmem_max` and `net.core.wmem_max` at
  4 MiB, so ROS discovery does not stall while components start
  ([Host UDP buffers](DEVELOPMENT_WORKBENCH.md#host-udp-buffers)).
- **Safety is the integrator's.** The e-stop and the safety chain are wired to
  the control box by the integrator. ManyForge is not safety-rated: its Stops
  are operational, not emergency stops.
- **Attended sessions only.** Someone stays at the e-stop whenever the motors
  are on.
- **The workbench.** Real robots run in the
  [workbench](DEVELOPMENT_WORKBENCH.md) (`./scripts/compose-dev.sh`); the image
  already contains the xArm driver.

## Site settings: the robot's address

A robot's IP address is a fact of the machine running ManyForge, not of the
Scenario. It lives in the site settings file, a JSON document:

```json
{
  "schema": "manyforge.site.v4",
  "device_addresses": { "lite6_main": "192.168.1.31" },
  "project_folders": ["/home/USER/Projects"]
}
```

- `schema` is `manyforge.site.v4` (older `v3`, `v2` and `v1` files are still
  accepted without the members they lack). Besides the members below, only
  the optional [disk limits](DEVELOPMENT_WORKBENCH.md#site-settings),
  `core_dumps`, `client_origins` and `ros` are accepted.
- `device_addresses` maps a key to a host name or IP address. Use lower-case
  keys (letters, digits, `.`, `_`, `-`, starting with a letter): the machine
  card accepts only those. Scenarios name the key, never the address.
- `project_folders` (optional) lists host folders shown in Composer's file
  pickers (see [Project folders](DEVELOPMENT_WORKBENCH.md#project-folders)).
- `model_folders` (optional, v4) lists the absolute host directories that
  [perception containers can read](DEVELOPMENT_WORKBENCH.md#model-folders).
- Keep the file anywhere on the host and set its **absolute** path before
  starting the workbench:

  ```bash
  export MANYFORGE_DEV_SITE_SETTINGS=/home/USER/manyforge.site.json
  ./scripts/compose-dev.sh start
  ```

  With the prebuilt image (`./manyforge`), the variable is
  `MANYFORGE_SITE_SETTINGS`:

  ```bash
  export MANYFORGE_SITE_SETTINGS=/home/USER/manyforge.site.json
  ./manyforge run
  ```

- The file is read when the workbench starts. After changing it, run
  `./scripts/compose-dev.sh stop`, then `start` again. A missing file or an
  invalid one stops `start` with its reason
  ([Site file errors](TROUBLESHOOTING.md#site-file-errors)).

Example: [`docs/examples/site/manyforge.site.example.json`](../examples/site/manyforge.site.example.json).

## The robot controller in the Scenario

An xArm is an arm with its **robot controller**. The robot controller is the
**owner** (driver process, connection, controller errors, power); its
**members** are the arm, the controller I/O and the tool I/O. In the
Deployment the owner is a component such as `ufactory.lite6_controller`; each
member row names its `owner` and `role` (`arm`, `controller_io`, `tool_io`).
In Composer, Add component lists the Lite 6 and the UF850 under **Robots**
("UFACTORY Lite 6"); adding one adds the arm with its robot controller and
I/O.

Use **All machines** on **Components** to change the Draft selections together.
Check which machines cannot follow the switch and review the lane changes in
Preview. Apply disables affected components before replacing them and does
not enable them. The header shows the applied lanes. **Mixed** means that
machines are running on different lanes. Check the actual selection of each
machine before Enable. A successful Mock run cannot verify physical calibration.

On the **Components** page, the robot controller's card
("<id> · robot controller") holds:

- **Lane:** `real`. The arm and its I/O run on the robot controller's lane.
- **Address (site settings key):** the key in `device_addresses`, e.g.
  `lite6_main`. It is stored as the owner's `lanes.real.device_address_ref`.
  Real requires this key. It stays in the Draft when you select Mock or Isaac.
  Only Real uses it.
- **Arm and I/O**, each with an **Active** box; select one for its settings.
  A deactivated member (`active: false`) stays in the file but isn't part of
  the running cell. The arm or an I/O bank can't be removed on its own, only
  deactivated; **Remove robot from Draft** removes the robot controller, the
  arm and its I/O.
  - With the **arm deactivated** the robot controller is I/O-only: the owner
    still runs the driver (so the I/O stream flows), but the arm has no
    controllers, its hardware stays inactive and the motors are never
    enabled. The arm is not in the Scene.
  - Deactivate an I/O member you don't use; a component that uses one of its
    signals must be changed first.
- **Controller status** (once connected): the controller's `mode`, `state`,
  `error`, `warning` and `motors_enabled`, as reported, for diagnosis.

## What each action does on an xArm

Actions are on the Components page (and `POST /api/components/{id}/actions`).
A member action is refused (`owner_not_prepared`) until the robot controller
is prepared. Load and Apply leave the affected components **prepared**, never
enabled.

| Component | Action | What happens |
| --- | --- | --- |
| Robot controller | Prepare | If not connected (no recent status report) or after Power off / Reboot: restart the robot controller's driver process and wait for its first report, at most the component's lifecycle timeout. Prepare only connects: it clears no controller error (an e-stop and the error it leaves stay as reported), and the motors are not switched on. An arm taken over from UFACTORY Studio or the pendant is released. |
| Robot controller | Recover | Connects as Prepare, then `clean_error`, read back three times 150 ms apart, and `clean_warn` if a warning is left. The motors are not switched on. An error that stays (an e-stop still pressed) fails the action. A servo error (C10–C17) isn't cleared: power-cycle the robot. |
| Robot controller | Power off | Members are disabled first, then the controller shuts down (`system_control(1)`). The robot controller shows offline ("shut down by the operator"), not a fault. Switch it on at the control box, then Prepare. The Composer asks for confirmation first. |
| Robot controller | Reboot | Members disabled first, `system_control(2)`, wait for the controller to go down and come back, then as Prepare. Offline ("rebooting") meanwhile. The Composer asks for confirmation first. |
| Arm | Prepare, Recover | **The motors stay off.** Wait for the arm controller to be loaded (Recover switches it off), keep the arm's hardware off, and wait for a recent status report. The Scene shows the real pose from the driver's joint topic. |
| Arm | Enable | **The motors switch on here.** The arm's hardware is switched on, which runs the driver's arming sequence `clean_error`, `clean_warn`, `motion_enable`, `set_mode(1)`, `set_state(0)` (also when the robot isn't ready after a takeover or an error: the hardware is switched off and on again); then fresh joint states. Then the check: a recent report with no error, mode 1, state ready or moving, all motors enabled, and every measured joint close to the controller's reported angle. Then the arm controller is switched on: the arm accepts motion. |
| Arm | Disable | Arm controller off, then hardware off. The arm stays prepared; Enable re-arms it. |
| Arm | (robot not ready) | When a status report shows the robot not ready while the arm controller or its joint states are on (an e-stop, an error, a takeover from Studio): both are switched off. Only Enable switches them on again. The vendor driver's own controller switching is answered without effect. |
| I/O | Prepare, Enable, Disable | Needs the driver's I/O stream; Enable allows output writes. |

Output writes to the controller and tool I/O go through ManyForge's I/O write
model: writes to one output within one I/O stream period are grouped (the
last one wins), a write the controller answered ends `succeeded`, and one it
did not answer ends `unknown` and is never resent. See
[I/O in ManyForge](../reference/IO_ARCHITECTURE.md#one-model-for-every-device).

Controller errors become faults of the robot controller (owner), naming the
members they concern, except an e-stop (C1–C3), which is a stop that gates
motion only: C31 protective stop, C22 self-collision, C10–C17 drive, C19/C33 communication, and so on. A mode or state change made in Studio
or on the pendant while the arm is enabled is "taken over outside ManyForge".
While the robot controller isn't usable, its members show **offline** with
`owner_unavailable`.

**Errors stay until cleared.** After an e-stop is released the controller
keeps the error (C2 for this cell's wiring, the control box emergency input)
until `clean_error`. That is normal: Load and Prepare work with the e-stop
pressed and never clear it. Once it is released, **Enable all** (or Recover
the robot controller, then Enable the arm) clears it with the motors off. If
the error comes back, the e-stop is still active.

## First session checklist

1. Robot on, network checked (`ping`), e-stop released and within reach.
2. Site file with your robot's key (the examples use `lite6_main`);
   `MANYFORGE_SITE_SETTINGS` set before `./manyforge run`
   (`MANYFORGE_DEV_SITE_SETTINGS` before `./scripts/compose-dev.sh start`);
   ManyForge (re)started.
3. **Load `examples/real_lite6_arm_observation.scenario`.** Arm only: both I/O
   members are deactivated, and the gripper is display-only (no output), so
   no gripper or wiring is needed. Load prepares the robot controller, then
   the arm: **the motors stay off**. A first session with the motors off is
   just Load (and Prepare if needed).
4. On the robot controller's card, read **Controller status**: expect `error`
   none and the motors off (typically `state` 4). A leftover error (e.g. C2
   after an e-stop) shows here and as the robot controller's **E-stop** (other
   errors as its fault): **Recover** the robot controller.
5. Check that the arm in the Scene matches the real pose (measured joints).
6. **Enable** the arm: **the motors switch on** and hold the pose (expect
   `mode` 1, `state` 2, `motors_enabled` 6); nothing moves. Then open
   **Robot Control** for attended, slow motion (jog), e-stop at hand.
7. To run a Program on the robot, press **Execute** (with the arm enabled, or
   **Activate and execute**), then **Run** on its motion group: every
   Program starts held. Stay at the e-stop.
8. Disable the arm when done; Power off the robot
   controller if the cell is closed.

Before the cell goes into production, restrict its ROS network: by default
any machine on the subnet with the same ROS middleware and domain can see
and call the cell
([Taking a cell to production: ROS network](DEVELOPMENT_WORKBENCH.md#taking-a-cell-to-production-ros-network)).

Then the pneumatic examples (configure the wiring and polarity to your cell
first; the values in the files are illustrative):

| Example | Needs |
| --- | --- |
| `real_lite6_pneumatic_valve_only` | A valve on controller output **CO0** (`true` closes). Close completes after its dwell; no grasp sensor. Controller I/O active, tool I/O deactivated. |
| `real_lite6_pneumatic_pick_and_place` | The same valve on CO0, plus a grasp sensor published as a ROS `std_msgs/Bool` on `/workcell/gripper/workpiece_grasped`, periodically (a sample older than 0.5 s counts as stale). |

## Add a camera and perception

### Connect a RealSense camera

The camera's driver runs in its own container (`manyforge-realsense:2.59.2`,
librealsense 2.59.2), as the workbench's user, not as root. It opens the
camera's USB device directly, so the host must make RealSense devices
readable and writable by every user. Install librealsense's device rules of
that same version on the host once:

```bash
curl -fsSL -o 99-realsense-libusb.rules \
  https://raw.githubusercontent.com/realsenseai/librealsense/v2.59.2/config/99-realsense-libusb.rules
sudo install -m 0644 99-realsense-libusb.rules /etc/udev/rules.d/99-realsense-libusb.rules
sudo udevadm control --reload-rules
sudo udevadm trigger
```

Then unplug the camera and plug it in again. Check it: `lsusb -d 8086:`
lists it (for example `Bus 002 Device 005: ID 8086:0b3a`), and
`ls -l /dev/bus/usb/002/005` (that bus and device) shows `crw-rw-rw-`.

Which camera a camera component uses:

- **No serial** (`runtime_configuration.camera` without `serial`): the only
  supported RealSense camera connected to the host. Prepare refuses with
  `starter_camera_not_found` when none is connected and with
  `starter_camera_ambiguous` when several are.
- **A serial**: the camera with that serial number, the one on its label
  and the one librealsense reports. Use it when several cameras are
  connected. Prepare finds that camera once and the driver gets only it. To
  read the serials of the connected cameras:

  ```bash
  docker run --rm --device-cgroup-rule 'c 189:* rmw' -v /dev/bus/usb:/dev/bus/usb \
    manyforge-realsense:2.59.2 rs-enumerate-devices -s
  ```

  The serial in the camera's USB descriptor (`lsusb -v`) can differ from
  it: don't use that one.

The camera is chosen at each Prepare and Recover, never while the driver
runs. After you move the camera to another USB port, Recover it.

### Assign it to perception

1. In the Scenario's Deployment, assign the camera to the perception
   component. Check that the selected camera publishes colour, depth and
   camera info on the same lane as perception. Check that the camera's
   optical frame resolves to the cell frame at capture time. See
   [Bin picking](../authoring/BIN_PICKING.md#the-perception-component).
2. With the camera enabled, prepare perception and check its Components
   card. **Awaiting camera** during Prepare or Recover means it is still
   waiting for camera data. Verify the streams, or Stop the pending action.
   Enable perception when Prepare completes.
3. For an eye-in-hand camera, open **Hand-eye calibration** on the enabled
   camera card. Follow the preview, separate calibration Scenario, and
   held-out validation steps. Release the calibration Program's motion
   group from the ordinary Program controls. The panel stages the accepted
   camera pose and record in the original Scenario's Draft for review and
   Apply. See [Hand-eye calibration](../authoring/BIN_PICKING.md#hand-eye-calibration).

## Troubleshooting

| Shown | Meaning | Do |
| --- | --- | --- |
| `start` stops with a site settings message | The site file path or content is invalid. | See [Site file errors](TROUBLESHOOTING.md#site-file-errors). |
| `site_settings_unavailable` (Apply/Load fails, naming the component) | No site settings file is configured. | Set `MANYFORGE_SITE_SETTINGS` (`./manyforge run`) or `MANYFORGE_DEV_SITE_SETTINGS` (development workbench) to the file's absolute path, restart ManyForge. |
| `site_device_address_ref_unknown` | The robot controller card's address key isn't in `device_addresses`. | Fix the key on the robot controller card, or add it to the site file and restart. |
| `xarm_status_unavailable` (Prepare fails), robot controller fault `fault_communication` | The controller sends no status report: unreachable, off, or the wrong address. | `ping` the address from the host; check power, cable, the address in the site file; then Prepare/Recover the robot controller. |
| `fault_process_exited` | The robot controller's driver process exited. | Prepare the robot controller (restarts it). |
| `fault_ros_transport_failed` | The component's ROS connection inside ManyForge failed. | Recover the component (rebuilds the connection). |
| `robot_controller_unresponsive`, `robot_controller_call_failed` | A controller call got no answer, or was refused. | Check the controller and its network link, then Recover. |
| The robot controller shows **E-stop**, "Emergency stop reported by the robot controller" (C1/C2/C3); its members show **Stopped by e-stop** | The e-stop is pressed, or it was released and the controller still holds the error. This is a stop, not a fault: the arm can't be enabled or moved until the error is cleared. | Release the e-stop, Recover the robot controller, Enable the arm (or **Enable all**). |
| `robot_error_not_cleared` (Recover fails) | The controller error stayed after `clean_error`, for example because the e-stop is still pressed. | Release the e-stop, Recover the robot controller, Enable the arm. |
| `fault_drive` (C10–C17) | Servo/drive error. | Power-cycle the robot at the control box, then Prepare. |
| `fault_external_control` | Studio or the pendant changed the mode/state. | Close the other client, Recover the robot controller, Enable the arm. |
| `xarm_not_ready`, `xarm_measured_joints_disagree`, `xarm_joint_angles_unavailable` (Enable fails) | The robot isn't ready, or measured and reported joints disagree. | Recover the robot controller, then Enable the arm again. |
| `owner_unavailable` on a member | The member is offline because its robot controller is offline, not prepared or in fault. | Look at the robot controller's state and fix that; the member follows. |
| `owner_not_prepared` | A member action before the robot controller is prepared. | Prepare the robot controller first. |
| `component_adapter_unknown` | No installed adapter for the model's lane row. | Check the model's `lanes.real` row; use a supported model. |
| **Observe parts** reports no fresh capture | The camera's colour or depth stream became stale. | Restore the streams before retrying Observe parts. See [Camera and perception](TROUBLESHOOTING.md#camera-and-perception). |
| Prepare of a camera fails with `starter_camera_not_found` | No supported RealSense camera is connected, none has the given serial, or the host lacks the device rules. | Connect the camera, check the serial, install the device rules ([Connect a RealSense camera](#connect-a-realsense-camera)), then Prepare. |
| Prepare of a camera fails with `starter_camera_ambiguous` | Several RealSense cameras are connected and the camera has no serial. | Enter the camera's serial in the Deployment, or connect only this camera. |
| Prepare fails with `starter_container_name_in_use` | A container of this component is left on the host, for example from before a restart of ManyForge. ManyForge never removes containers it doesn't own. | Remove it on the host (`docker rm -f manyforge-camera-<component id>`), then Prepare. |
| `fault_process_exited` with vendor code `starter_container_remove_failed` | The component's container exited and Docker could not remove it. | Recover the component (removes it again). If that fails too, remove the container on the host. |
| `component_process_stop_failed` | The process stop failed and the component remains faulted. | Correct the failure and use **Recover** on the affected component. See [Component process failed to stop](TROUBLESHOOTING.md#component-process-failed-to-stop). |

## For assistants (MCP/REST)

REST routes and their MCP counterparts expose:

- component states, including the robot controller's `details` (mode, state, error,
  warning, motors), faults with their codes, `owner_id`/`role` and
  `owner_unavailable` reasons: `GET /api/components`;
- the cell latch: `GET /api/cell/latch`; Execute/Resume readiness:
  `GET /api/program/readiness`;
- an Apply/Load result and its error code (e.g. `site_settings_unavailable`);
- component actions (Prepare, Recover, Enable, ...):
  `POST /api/components/{id}/actions`.

Ask the operator for: the site settings file and its key, restarting the
workbench, robot power and network (`ping`), the e-stop, and confirmation that
someone is attending before any Enable or motion.
