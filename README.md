<p align="center">
  <img src="docs/media/manyforge-logo.svg" alt="ManyForge logo" width="112">
</p>

<h1 align="center">ManyForge</h1>

<p align="center">
  <b>Program robot arms visually. Run the same Program in simulation and on the real robot.</b><br>
  A vendor-neutral manipulation framework built on ROS 2.
</p>

<p align="center">
  <img src="docs/media/manyforge-preview.gif" alt="ManyForge Composer: authoring and running a Lite 6 pick-and-place Program" width="900">
</p>

## DISCLAIMER

This software is released under the Apache 2.0 license (see [LICENSE](LICENSE)
and [NOTICE](NOTICE)).

**Safety notice:** ManyForge does **not** implement functional safety. You
**must** integrate appropriate safety measures compliant with local
regulations, including hardware emergency stops and safety-rated controls,
and perform a risk assessment before deploying on real hardware.

**Pre-1.0:** ManyForge is under active development; interfaces and file
formats may change between minor releases.

---

<p align="center">
  <img src="docs/media/manyforge-overview-1.png" alt="ManyForge overview: authoring and operation in the browser, AI assistant, and Program building blocks" width="900"><br>
  <img src="docs/media/manyforge-overview-2.png" alt="ManyForge overview: runtime, one Program on Mock, Isaac Sim and Real lanes, 6D pose with NVIDIA Isaac, supported hardware" width="900">
</p>

## What is ManyForge?

ManyForge brings the way industrial robots are programmed together with ROS 2
and modern motion planning. You build a **cell** from components (arms,
grippers, I/O devices, sensors), compose a **Program** as a behaviour tree in
the Composer, and execute it with collision-checked motion planning, proper
Stops and live monitoring. The same Program runs on every lane:

| Lane | What runs | Use it for |
| --- | --- | --- |
| **Mock** | Simulated ros2_control hardware, no simulator or robot | Authoring, offline checks, CI |
| **Isaac** | A scene open in NVIDIA Isaac Sim, through its ROS 2 bridge | Physics, perception and full-cell rehearsal |
| **Real** | The robot through its vendor driver | Production, with the integrator's safety system |

Every lane goes through ros2_control and the stock joint trajectory
controller, so what you rehearse in Mock or Isaac is what the robot executes.

### Highlights

- **Composer**: a browser-based editor for Programs, Scenes and Deployments,
  with a live 3D view of the cell.
- **Behaviour-tree Programs**: sequences, fallbacks, parallels, retries and
  timers, plus motion, gripper, I/O, geometry and vision nodes.
- **Motion you can trust**: RoboPlan planning with collision checks before
  dispatch and runtime collision monitoring, within the vendor's TCP speed
  limits.
- **Blending and preemption**: consecutive moves blend through a smooth corner
  without stopping, and a higher-priority motion can replace one in flight.
- **Bin picking**: observe the parts in a bin, pick them one at a time and end
  when it is empty ([guide](docs/authoring/BIN_PICKING.md)).
- **Data exchange**: a Program sends requests to external devices and uses
  their replies ([guide](docs/authoring/DATA_EXCHANGE.md)).
- **Stops, holds and recovery**: Stop profiles (soft on the path, or
  spring-back), operator Stops per motion group, rules on
  signals (light curtains, part-lost), retries and operator recovery.
- **Components, not code**: arms, grippers, I/O devices and sensors are
  configured in a Deployment; a Program runs on any compatible Deployment.
- **ROS network settings**: middleware, domain and discovery scope are set per
  cell ([guide](docs/operations/DEVELOPMENT_WORKBENCH.md#taking-a-cell-to-production-ros-network)).
- **Optional AI assistant**: an OpenAI-compatible model can edit the Draft
  through the Composer's tools; you review and Apply.

### Supported robots and tools

- **UFACTORY**: Lite 6 and UF850 in Mock, Lite 6 in Isaac, and
  xArm-family robots on Real through the vendor driver (Lite 6 tested on
  hardware), with their controller and tool I/O.
- **Universal Robots**: UR5e and UR10e in Mock, UR10e in Isaac.
- **Grippers**: UFACTORY Lite gripper (pneumatic) and xArm gripper, Robotiq
  2F-85 and 2F-140, generic valve-driven pneumatic grippers, and
  [PincOpen](docs/operations/ISAAC_LITE6_PINCOPEN_BIN_PICKING.md).
  PincOpen works in Mock and Isaac. ManyForge has no driver for the real gripper.

The Real lane drives UFACTORY robots only; Universal Robots arms and Robotiq
grippers run in Mock and Isaac.

Other robots are added as components with a vendor adapter; see
[Adding a component](docs/authoring/ADDING_A_COMPONENT.md).

## Quick start

You need a Linux host (amd64 or arm64, Jetson AGX Thor and Orin included)
with Docker and bash (no host Python needed); see the
[prerequisites](docs/operations/DEVELOPMENT_WORKBENCH.md#prerequisites).
The prebuilt ManyForge image, published with each release as
`ghcr.io/pastoriomarco/manyforge:<VERSION>`, holds the complete application:
no checkout, nothing compiles at start. Copy its launcher kit into an empty
folder and run it:

```bash
mkdir -p ~/manyforge && cd ~/manyforge
docker run --rm --entrypoint tar ghcr.io/pastoriomarco/manyforge:<VERSION> \
  -c -C /workspace VERSION manyforge scripts/compose-dev.sh | tar -x
./manyforge run --project examples/mock_lite6_pick_and_place.scenario
```

Open **http://localhost:9000** (from another machine,
`http://<this machine's address>:9000`), press **Execute**, then **Run**: the Lite 6
picks the part and places it. `./manyforge status` inspects it,
`./manyforge logs` shows its log and `./manyforge stop` stops it. It runs as
the container `manyforge` and keeps its data under `.manyforge/` in that
folder.

To develop ManyForge, work from a checkout instead (Git also needed):

```bash
git clone https://github.com/pastoriomarco/manyforge.git
cd manyforge
./scripts/compose-dev.sh pull
./scripts/compose-dev.sh start --project examples/mock_lite6_pick_and_place.scenario
```

and open **http://localhost:3000** (the GUI with hot reload). `pull` fetches
the ROS image published for this release
(`ghcr.io/pastoriomarco/manyforge-ros:<VERSION>`, ROS 2 and dependencies,
about 4.1 GB). `start` then builds ManyForge's own programs from the
checkout, so the first start takes a while; later starts are incremental.

| Install option | Commands | Use it when |
| --- | --- | --- |
| **1. Run the prebuilt ManyForge image** (default) | `./manyforge run` from the launcher folder | You want to use ManyForge. |
| **2. Pull the ROS image, build ManyForge from the checkout** | `./scripts/compose-dev.sh pull`, then `start` | You develop ManyForge. |
| **3. Build the ROS image from source** | `./scripts/compose-dev.sh build` (about an hour), then `start` | You changed the ROS Dockerfile, run a checkout that is not a release, or cannot reach `ghcr.io`. |
| **4. Operator launcher** (advanced) | [Operator runbook](docs/operations/MANYFORGE_OPERATOR_RUNBOOK.md) | The stack must run from a digest-checked package, served on the LAN at port 9000. |

The [workbench guide](docs/operations/DEVELOPMENT_WORKBENCH.md#install) has
each option in full: what to check after the first start, how to update to a
new version and how to fall back.

- Omit `--project` to start with the empty Untitled Scenario open.
  `./scripts/compose-dev.sh status` inspects the workbench and
  `./scripts/compose-dev.sh stop` stops it. Starting the workbench does not run
  its test suite or authorize robot motion.
- The [examples](examples) folder has about 30 Scenarios: `mock_*` run
  anywhere, `sim_*` need Isaac Sim, `real_*` need the robot.

### Real robots

Machine facts (robot addresses, extra project folders) go in a site settings
file, `{"schema":"manyforge.site.v4","device_addresses":{"lite6_main":"192.168.1.31"}}`;
export its absolute path as `MANYFORGE_SITE_SETTINGS` before `./manyforge run`
(`MANYFORGE_DEV_SITE_SETTINGS` before `./scripts/compose-dev.sh start`).
Scenarios name the address key, never the address. Physical robot use
requires attended sessions and the integrator's own safety system; a
simulated run does not qualify a physical robot. See
[Real robot setup](docs/operations/REAL_ROBOT_SETUP.md).

ROS discovery is plain ROS by default: every machine on the subnet with the
same middleware and domain finds the cell, with nothing to set. Before
production, restrict it and give the cell its own domain
([Taking a cell to production: ROS network](docs/operations/DEVELOPMENT_WORKBENCH.md#taking-a-cell-to-production-ros-network)).

### Isaac Sim

Open the matching scene with its ROS 2 bridge and Simulation Interfaces in
Isaac Sim separately, then load the corresponding `sim_` Scenario. The
workbench does not start Isaac or load the world. Use the same ROS
middleware and domain on both machines (Fast DDS and domain 0 by default);
with the default plain ROS discovery Isaac Sim on another machine is found
with nothing else to set
([Isaac Sim ROS environment](docs/operations/STACK_SETUP.md#isaac-sim-ros-environment)). Keep Isaac at about
real time: the arm controllers follow wall-clock time. A simulation that is
not playing never blocks Activate or Execute; its robots show **Simulation
not playing** and refuse new motion until it plays.

## Using ManyForge

A Scenario project contains the Program, Deployment, assignment and
referenced assets.

- **Save** persists authored changes; **Apply** makes the selected
  configuration available to the runtime.
- After a start the read-only "Untitled" Scenario is open: compose and Apply
  at once, then **Save As** to name and place it. **New** empties the cell and
  replaces what is open with Untitled.
- **Load** is New, then Apply of the chosen Scenario; its components come up
  prepared, not enabled.
- **Execute** starts the Program (**Activate and execute** prepares and
  enables every active component first). Every Program starts held: press
  **Run** on its motion groups to move.
- Inspect component states and **Runtime/history** before issuing motion; every
  component action and Load/Apply outcome is recorded there. Do not infer
  command success from a lost connection.

Configured host project folders appear in Composer as `/projects/<name>`. Use
the displayed container path or a relative path in the picker, not a pasted
host path. After changing configured folders, stop the workbench and start it
again to update their mounts. See
[Project folders](docs/operations/DEVELOPMENT_WORKBENCH.md#project-folders).

Every start begins with an empty cell. The journals of previous runs are kept
under the workbench's runtime state root in `previous-runs/`; retention is
limited, see the [session note](docs/operations/FRESH_CHECKOUT_CHECKLIST.md).

The optional Composer AI tab uses your OpenAI-compatible model server,
configured through an `ai_model` component and an AI assistant component. See the
[assistant setup guide](docs/operations/ASSISTANT_E2E_COOKBOOK.md).

The [documentation index](docs/INDEX.md) covers the workbench, authoring and
API references; the [interrupts guide](docs/authoring/INTERRUPTS.md) explains
signals, node rules and global rules.

## Architecture

The Program runner orchestrates Program nodes. The ROS-free execution kernel
owns motion execution and Stop semantics; ManyForge's collision layer
validates and monitors motions. Deployment and component owners manage the
selected configuration and component lifecycle; vendor specifics live in
vendor adapters, so the core stays vendor- and lane-neutral. Composer presents
and edits those owners' state; it is not the authority for robot motion. See
[Architecture](docs/reference/ARCHITECTURE.md).

## Safety

ManyForge does **not** implement functional safety. Its software Stops,
command gates and acknowledgement controls are not safety-rated functions.
Integrate appropriate safety measures compliant with local regulations,
including hardware emergency stops and safety-rated controls, and perform a
risk assessment before using real hardware. Robot safety must be handled by
separate hardware or controller-level solutions. Closing the browser does not
stop the runtime.

## Versioning, releases, security

- **Version:** [VERSION](VERSION) (SemVer). Every package declares the same
  version; `./scripts/ci/verify-version-sync.sh` checks it.
- **Release notes:** [CHANGELOG.md](CHANGELOG.md). Releases are `vX.Y.Z` tags
  on `main`: `v0.1.0`, `v0.2.0`, `v0.2.1`, `v0.3.0`, `v0.3.1`, `v0.4.0`, `v0.4.1`, `v0.4.2`, `v0.5.0`, `v0.5.1`, `v0.5.2`, then `v0.5.3`.
- **Pinned companions:** a release builds the UFACTORY xArm driver from the
  fork `pastoriomarco/xarm_ros2`, branch `lyrical-no-gazebo`, at the commit in
  `Dockerfile.ros-lyrical-full` (`XARM_SOURCE_COMMIT`) and
  `manyforge_xarm_control/vendor/driver.yaml`; for `v0.5.3` that is
  `3654c9afef9c51c3bd6723d65ccecca166bc38b0`. The release procedure is in
  [CONTRIBUTING.md](CONTRIBUTING.md#releases).
- **Reference image:** each release publishes the workbench's ROS image as
  `ghcr.io/pastoriomarco/manyforge-ros:<VERSION>` for amd64 and arm64
  (`./scripts/compose-dev.sh pull`). It holds ROS 2 and dependencies only;
  [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) lists what it
  redistributes.
- **Security:** report vulnerabilities as described in
  [SECURITY.md](SECURITY.md), not in public issues.

## Contributing and project information

See [CONTRIBUTING.md](CONTRIBUTING.md) for development and test instructions.
Agents should also read [AGENTS.md](AGENTS.md). Feedback is welcome: open an
issue or a pull request.

ManyForge is licensed under Apache 2.0; see [LICENSE](LICENSE) and
[NOTICE](NOTICE).
