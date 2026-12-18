# Start after a host reboot

By default ManyForge does not start by itself after a host reboot: the
container stays `Exited` and an operator runs `./manyforge run` again. A
cell that must come back after a power loss can opt in to an automatic start.
It is off until you install it.

## What the automatic start does

It runs the same command an operator would, `./manyforge run --project
<scenario folder>`, once, when the host boots:

- The cell starts as a fresh, empty cell with the chosen Scenario loaded
  (the ordinary startup Load). Nothing from before the reboot is adopted or
  replayed.
- On the Real lane the Load connects to the robot controllers and prepares
  them. It clears no controller error and switches no motor on.
- Nothing moves, and no Program starts, until an operator presses **Execute**
  in the HMI (or an operator client sends Execute). No Activate, Execute or
  Reset is submitted automatically. E-stops, robot power and the cell's
  physical safety stay the integrator's.
- If ManyForge ends the application later (a process exited, a fault), it is
  not restarted. Read the log and start it again.

## Install it

The unit file [`examples/systemd/manyforge.service`](../../examples/systemd/manyforge.service)
runs the launcher at boot after Docker. Copy it, set the two paths, and enable
it:

```bash
sudo install -m 644 examples/systemd/manyforge.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable docker.service
sudo systemctl enable --now manyforge.service
```

The service user needs Docker access and read access to the kit directory
(`/opt/manyforge`). The unit keeps the launcher's state and evidence in
`/var/lib/manyforge` (`StateDirectory` and `MANYFORGE_DATA_DIR`), so the kit
can stay root-owned. The launcher takes the image from `MANYFORGE_IMAGE` or,
without it, from the kit's `VERSION` file: copy `VERSION` into the kit
directory, or pin the image in `/etc/manyforge/manyforge.env` (for example
`MANYFORGE_IMAGE=ghcr.io/pastoriomarco/manyforge:<version>` and
`MANYFORGE_SITE_SETTINGS=/etc/manyforge/site.json`; the variables are those of
`./manyforge`). To turn the automatic start off
again:

```bash
sudo systemctl disable --now manyforge.service
```

`TimeoutStartSec` covers the whole start: the preparation (checks, an image
pull, build steps) and then the readiness wait, whose own limit
(`MANYFORGE_START_TIMEOUT_SECONDS`, 900 s by default) starts after the
preparation. The unit allows an hour; raise it for a slow first pull. A start
that fails is not retried.

Check a running cell with `./manyforge status`. The unit reads `active` while
its start succeeded; it does not follow the cell afterwards.

## Why a launcher unit and not a Docker restart policy

`docker run --restart` (or `docker start`) would bring back the old container
with the old session. The launcher instead removes the stale container, keeps
its evidence, claims a new session, checks the disk and ROS settings, and
only then loads the Scenario; a restarted old container skips all of that and
is not supported (see [the development workbench](DEVELOPMENT_WORKBENCH.md)).
A unit that calls `run` at boot reuses that one start path, so a boot start
and an operator start behave the same, and it needs no change inside the
image. Stopping the unit runs `./manyforge stop`, which halts the cell and
waits for every step, so a host shutdown ends the cell cleanly.

A client such as an HMI on the same host connects to Composer on port 9000;
a browser on another machine must be listed under `client_origins` in the
[site settings](DEVELOPMENT_WORKBENCH.md#site-settings). Origins listed there
are trusted callers of Composer's REST API, its `/ws/control` session and its
optional MCP transport.
