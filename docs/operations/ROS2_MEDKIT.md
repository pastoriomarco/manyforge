# ros2_medkit

ManyForge can run [ros2_medkit](https://github.com/selfpatch/ros2_medkit)
(0.7.2 with two additions, below) beside the cell in one optional
container. The container holds
medkit's gateway and fault manager and ManyForge's bridge,
`manyforge_medkit_adapter`. The bridge sits outside ManyForge's core and
execution path. It reads ManyForge's state and never commands the cell:
clearing a fault in medkit changes nothing in ManyForge.

## Build

The image is the upstream `ros2_medkit-lyrical:0.7.2` image with its gateway
rebuilt from a ros2_medkit source that adds:

- the manifest reload, `POST /api/v1/manifest/reload`;
- the `deployer` role, which allows the manifest reload and nothing else.

Only the gateway is compiled, against the image's installed workspace; every
other medkit package, the fault manager included, is the image's. The source
is `https://github.com/pastoriomarco/ros2_medkit.git`, pinned to commit
`3c1953a2178b7d31885255a0057f374fd57edc64`. `MANYFORGE_MEDKIT_SOURCE` names
another one, as a git URL pinned to a commit (`<url>#<commit>`) or as the
path of a checkout:

```bash
docker compose --profile medkit build medkit
```

## Start and stop

Start ManyForge first, then:

```bash
docker compose --profile medkit up -d medkit
```

| Setting | Default | Meaning |
| --- | --- | --- |
| `MANYFORGE_URL` | `http://127.0.0.1:9000` | ManyForge's address (the development workbench serves on `http://127.0.0.1:9020`) |
| `MANYFORGE_DEV_RUNTIME_STATE_ROOT` | `./.manyforge-dev/runtime/manyforge-development-workbench` | ManyForge's runtime state root. Compose mounts only `current/ros-discovery` read-only. For `./manyforge run` the root is `<kit>/.manyforge/runtime/manyforge`. |
| `MANYFORGE_MEDKIT_GATEWAY_HOST` | `127.0.0.1` | The gateway's bind address |
| `MANYFORGE_MEDKIT_GATEWAY_PORT` | `8080` | The gateway's port |
| `MANYFORGE_MEDKIT_IMAGE` | `manyforge-medkit` | The built image's name |
| `MANYFORGE_MEDKIT_SOURCE` | the pinned commit above | The ros2_medkit source the build compiles the gateway from (build only) |

`docker compose --profile medkit down` stops it. After ManyForge starts a new
session, run `docker compose --profile medkit up -d --force-recreate medkit`
to bind the new session's discovery directory.

The container runs as `medkit` with UID 1000. The workbench runs under
the launching user’s UID. For this sidecar, launch the workbench as UID 1000
so the owner-only discovery files are readable through the read-only mount.
The sidecar joins the cell’s ROS graph with the session's client settings in
`environment.json` (the site settings' `ros` middleware, domain and
discovery). Start ManyForge before starting medkit. Manual discovery variables are not passed
to medkit. With manual discovery, medkit exits with status 78 and reports
`medkit_manual_discovery_unsupported`. The main session can still use manual discovery.

## What medkit shows

| medkit | ManyForge |
| --- | --- |
| Area | The cell |
| Component | Each component of the applied cell, plus `_manyforge` (ManyForge itself) |
| App | Each ManyForge process (the Manager's runtime units), located on `_manyforge` |
| Fault | Each component fault and each active alarm |

The entities come from the applied cell. When an Apply completes, the bridge
writes the gateway's manifest file (`/var/lib/manyforge-medkit/manifest.yaml`
in the container) and, when the content changed, asks the gateway to reload
it (`POST /api/v1/manifest/reload`). It also asks once when it first connects
to ManyForge, in case the gateway read the file before the bridge wrote it.
The container starts the bridge only once the gateway answers its health
route, so that first request reaches it.
The gateway validates the new manifest as at start and swaps its entity tree
at once; clients connected to it stay connected, and an entity the cell no
longer has answers as unknown. If the gateway refuses the manifest, it keeps
the previous tree and the bridge logs the gateway's error code
(`x-medkit-manifest-invalid`) with the validation errors; it does not retry.
A gateway that does not answer is logged as `gateway-unreachable`. Faults are
not touched by a reload: a fault of a removed component stays in medkit's
fault list until it is cleared. Entity ids are ManyForge's
ids; an id that medkit cannot use (it contains `.`) is written as `_` plus
the hexadecimal of its bytes.

### Faults

| ManyForge | medkit fault |
| --- | --- |
| A component fault | Code `manyforge.<component>.<error code>`, severity CRITICAL, reported under the component |
| An active alarm | Code `manyforge.<entity>.<alarm definition>`, severity from the alarm's priority (critical → CRITICAL, high → ERROR, medium → WARN, low → INFO), reported under its component, or under `_manyforge` for cell-wide and operation alarms (the latter add the alarm's condition id to the code) |

A raised condition is reported FAILED and a cleared one PASSED. medkit
confirms on the first FAILED and heals on the first PASSED. The description
is the catalog text plus the History record (`[History: <activation id>]`),
which finds the record in ManyForge's History search. The component-fault
alarm is not reported separately: it is the History record of the component
fault.

When the bridge connects, it reconciles: it reports every active condition
again, and reports PASSED for each open `manyforge.` fault in medkit that is
no longer active.

### Topics

The bridge publishes canonical JSON in `std_msgs/msg/String`, each frame
carrying its `schema_version`:

| Topic | Schema | Published |
| --- | --- | --- |
| `/manyforge/cell/configuration` | `manyforge.medkit_cell_configuration.v1` | at Apply, latched |
| `/manyforge/components/<id>/configuration` | `manyforge.medkit_component_configuration.v1` | at Apply, latched |
| `/manyforge/processes/<id>/configuration` | `manyforge.medkit_process_configuration.v1` | at Apply, latched |
| `/manyforge/cell/state` | `manyforge.medkit_cell_state.v1` (cell latch and run readiness) | on change, while subscribed |
| `/manyforge/components/<id>/state` | `manyforge.medkit_component_state.v1` | on change, while subscribed |
| `/manyforge/processes/<id>/state` | `manyforge.medkit_process_state.v1` | on change, while subscribed |

Latched topics are transient local: a late subscriber receives the latest
configuration. A state topic without a subscriber builds no frame; a new
subscriber receives the entity's state at the next change in the cell.

## Security

The gateway binds `127.0.0.1` and authentication is on for every write. Its
one client is the bridge, with the `deployer` role and a secret generated at
each container start that never leaves the container. That role allows only
the manifest reload; every other write, operation and configuration is
refused. Out of the box the gateway exposes
every ROS service and action it finds as an operation, including trajectory,
controller-manager and robot-driver services; a client could otherwise move
or reconfigure the robot outside ManyForge's Stop, attribution and Apply
checks. Keep it bound to localhost unless the network is segmented.

## Storage

medkit's fault database, freeze frames and rosbag capture are medkit's own.
ManyForge does not configure or bound them; see medkit's fault manager
documentation.

## Tests

| Layer | Command | Needs |
| --- | --- | --- |
| Hermetic (mapping, reconciliation, manifest, topics, stream, manifest reload) | `pytest manyforge_medkit_adapter/tests/test_faults.py manyforge_medkit_adapter/tests/test_manifest_topics.py manyforge_medkit_adapter/tests/test_gateway.py` | pytest |
| Real fault manager | `pytest manyforge_medkit_adapter/tests/test_medkit_integration.py` in the medkit container | a running fault manager with `/opt/manyforge/medkit/fault_manager.yaml` |
