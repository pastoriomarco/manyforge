# A2 per-Apply gate on the Orin

OD-488 (28-30); procedure: the A2 gate runbook (written for Thor), run here
on the Orin. One fresh cell per RMW (`rmw_fastrtps_cpp`, `rmw_cyclonedds_cpp`,
`rmw_zenoh_cpp`), one at a time (host network, Composer on 3000), CPU only,
everything under `/mnt/nova_ssd`, an unused ROS domain per cell, no
`ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST` (runbook §2), no builds or other
cells meanwhile.

`load_soak.py` has `--no-freeze-watch` (checked: scripts/soak/load_soak.py
`--no-freeze-watch`, "no gdb backtraces of frozen nodes"). It now also
records each attempt's Apply-level rows (`apply_rows`: `accepted_at_ns`,
`end.finished_at_ns`) from which the Apply time is computed.

## 0. Once per session

```bash
TREE=/mnt/nova_ssd/gate-050/tree          # the 0.5.0 checkout under test
IMG=manyforge-lat:050
W=/mnt/nova_ssd/gate-050
A2=$W/a2-$(date +%Y%m%d-%H%M)
mkdir -p "$W/bin" "$A2"
cat > "$W/bin/docker" <<'EOF'
#!/usr/bin/env bash
if [[ ${1:-} == run ]]; then shift; exec /usr/bin/docker run --runtime runc -e NVIDIA_VISIBLE_DEVICES=void "$@"; fi
exec /usr/bin/docker "$@"
EOF
chmod +x "$W/bin/docker"
docker image inspect -f '{{.Id}}' $IMG > "$A2/image-id.txt"
```

## 1. Per transport (repeat with each RMW, a new domain and a new cell)

```bash
RMW=rmw_fastrtps_cpp DOMAIN=91      # then rmw_cyclonedds_cpp 92, rmw_zenoh_cpp 93
CELL=mf-a2-${RMW#rmw_}; CELL=${CELL%_cpp}
D=$A2/$RMW; mkdir -p "$D"
"$W/bin/docker" run --rm $IMG bash -lc "source /opt/ros/\$ROS_DISTRO/setup.bash; ros2 pkg prefix $RMW" > "$D/rmw-prefix.txt"
cd "$TREE" && PATH="$W/bin:$PATH" MANYFORGE_DEV_IMAGE=$IMG MANYFORGE_DEV_CONTAINER_NAME=$CELL \
  MANYFORGE_DEV_CACHE_BASE=$W/cache MANYFORGE_DEV_RUNTIME_STATE_ROOT=$W/state/$CELL \
  MANYFORGE_DEV_BUILD_JOBS=10 RMW_IMPLEMENTATION=$RMW ROS_DOMAIN_ID=$DOMAIN \
  ./scripts/compose-dev.sh start 2>&1 | tee "$D/start.log"
# The cell's whole log from the start, timestamped, bounded at 4 GiB.
(docker logs --timestamps --follow "$CELL" 2>&1 | head -c 4G > "$D/cell.log") &
LOGGER=$!
docker exec "$CELL" env | grep -E '^(RMW_IMPLEMENTATION|ROS_DOMAIN_ID|FASTDDS|ROS_AUTOMATIC)' > "$D/cell-env.txt"
```

Fast DDS gets `FASTDDS_BUILTIN_TRANSPORTS=UDPv4` from the launcher by default.
For Zenoh the launcher starts its `rmw_zenohd` sidecar; record it:
`docker ps --format '{{.Names}} {{.Image}}' | grep -i zenoh >> "$D/cell-env.txt"`.

Optional, for the exact participant count (DDS only; runbook §4), from before the
first Load, in the cell's network namespace (host network here):
`sudo timeout 3h tcpdump -i lo -s 0 -C 512 -W 8 -w "$D/discovery.pcap" udp &`
(bounded: 8 files of 512 MB). The analyser does not read it.

Cold Loads, 20 per Scenario (runbook §3, §5):

```bash
cd "$TREE" && timeout 4h python3 scripts/soak/load_soak.py --base-url http://127.0.0.1:3000 \
  --container "$CELL" --no-freeze-watch --cases a --repeat 20 \
  --scenarios mock_dual_arm_separate_groups mock_dual_arm_shared_group mock_dual_arm_workbench \
  --out "$D/soak" 2>&1 | tee "$D/soak.log"
kill $LOGGER
cd "$TREE" && MANYFORGE_DEV_CONTAINER_NAME=$CELL ./scripts/compose-dev.sh stop --keep-evidence
```

Rotate the transport order between sessions (runbook §5).

## 2. Analyse the three transports

Budgets are arguments; none is frozen. Leave one out and that criterion is
UNJUDGED (verdict OPEN).

```bash
cd "$TREE" && python3 scripts/soak/a2_gate/a2_gate.py --out "$A2/report" --min-loads 20 \
  --run rmw_fastrtps_cpp   "$A2/rmw_fastrtps_cpp/soak"   "$A2/rmw_fastrtps_cpp/cell.log" \
  --run rmw_cyclonedds_cpp "$A2/rmw_cyclonedds_cpp/soak" "$A2/rmw_cyclonedds_cpp/cell.log" \
  --run rmw_zenoh_cpp      "$A2/rmw_zenoh_cpp/soak"      "$A2/rmw_zenoh_cpp/cell.log" \
  [--max-apply-p95-ms N] [--max-apply-max-ms N] [--max-process-starts-per-load N]
```

Output: `a2_summary.txt` (one row per transport, then each criterion),
`a2_summary.json` (with per-attempt counts). Exit 0 PASS, 1 FAIL, 2 OPEN.

Lost replies, `robot_description` waits and `component_launch_not_settled`
default to a budget of 0. The participant count stays `unmeasured` (process
starts per Load are a proxy only); the runbook withholds that gate without
SPDP (DDS) or router session (Zenoh) evidence.
