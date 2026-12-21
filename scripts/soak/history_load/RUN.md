# History queue load gate on the Orin

ENGINE-REBUILD-REVIEW §8.5 row "History queue (OD-494 (14))". Mock lane, one
disposable cell, CPU only, everything under `/mnt/nova_ssd` (never the eMMC).
No other workbench may run on the Orin meanwhile (the cell uses the host
network: Composer on 3000).

## 0. Once per session

```bash
TREE=/mnt/nova_ssd/gate-050/tree          # the 0.5.0 checkout under test
IMG=manyforge-lat:050
W=/mnt/nova_ssd/gate-050
OUT=$W/history-load-$(date +%Y%m%d-%H%M)
mkdir -p "$W/bin" "$OUT"
# CPU-only: every `docker run` the launcher makes gets the runc runtime.
cat > "$W/bin/docker" <<'EOF'
#!/usr/bin/env bash
if [[ ${1:-} == run ]]; then shift; exec /usr/bin/docker run --runtime runc -e NVIDIA_VISIBLE_DEVICES=void "$@"; fi
exec /usr/bin/docker "$@"
EOF
chmod +x "$W/bin/docker"
```

## 1. Start the cell (Fast DDS, isolated domain)

```bash
CELL=mf-history-load
cd "$TREE" && PATH="$W/bin:$PATH" MANYFORGE_DEV_IMAGE=$IMG MANYFORGE_DEV_CONTAINER_NAME=$CELL \
  MANYFORGE_DEV_CACHE_BASE=$W/cache MANYFORGE_DEV_RUNTIME_STATE_ROOT=$W/state/$CELL \
  MANYFORGE_DEV_BUILD_JOBS=10 RMW_IMPLEMENTATION=rmw_fastrtps_cpp ROS_DOMAIN_ID=88 \
  ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST ./scripts/compose-dev.sh start 2>&1 | tee "$OUT/start.log"
```

## 2. Generate the two Scenarios (in the cell: needs the image's rfc8785/PyYAML)

```bash
docker exec "$CELL" bash -lc 'source /opt/manyforge/venv/bin/activate 2>/dev/null; \
  python3 scripts/soak/history_load/build_scenarios.py'
```

It writes `scripts/soak/history_load/history_{io_write,wait}_loop.scenario`
(git-ignored), which the workbench loads as `/workspace/scripts/soak/history_load/...`.

## 3. The two 30-minute phases

```bash
cd "$TREE" && timeout 2h python3 scripts/soak/history_load/history_load.py \
  --base-url http://127.0.0.1:3000 --out "$OUT" --minutes 30 \
  --commit "$(git -C "$TREE" rev-parse --short HEAD)" 2>&1 | tee "$OUT/driver.log"
```

`--minutes` below 30 is labelled `diagnostic` (summary.txt/json `kind`), never release.
The burst rates (first interval, first second, max sampled, first-overflow bracket) are
historian-side arrivals (accepted + overflow), not producer demand; health is sampled
before/after the run POST, then every 0.1 s for the first second.

A 1-minute dry run first: `--minutes 1 --out $OUT/dry`. Output: `summary.txt`
(PASS/FAIL/UNJUDGED per criterion and phase), `summary.json`, `samples-<phase>.jsonl`
(bounded, `--max-output-mb`, default 20). Exit 0 = PASS.

After Reset and drain, the gate checks evidence from the phase's application
start and Program run. It checks repeated successful full attempts
of both `clamp_on` and `clamp_off` for writes. For the wait loop it looks for
a positive `wait_part` success count in `program_node_counts`. The initial
input read and first successful wait alone cannot establish repetition.
Overlapping reads count each sequence once.

The count window lasts five seconds. A shorter diagnostic without enough
evidence is UNJUDGED. A failure such as overflow still fails the phase.
Record rates describe History traffic. A single count row can represent
many attempts, so these rates do not measure Program iterations per second.

Keep the cell's log for a FAIL (bounded):
`docker logs --timestamps "$CELL" 2>&1 | tail -c 512M > "$OUT/cell.log"`.

Stop the cell: `cd "$TREE" && MANYFORGE_DEV_CONTAINER_NAME=$CELL ./scripts/compose-dev.sh stop`.

## 4. latency_motion and Stop against 0.4.2 (after the phases)

The latency suite starts its own rig (a fresh cell), so stop the gate cell
first. Same machine, idle:

```bash
cd "$TREE" && MF_LATENCY_CPU_ONLY=1 ./scripts/latency/run-latency-suite.sh measure \
  --tree "$TREE" --image $IMG --label 0.5.0 --out $W/latency-050 --paths motion_reaction,stop --machine orin
./scripts/latency/run-latency-suite.sh compare --base <0.4.2 Orin results.json> --new $W/latency-050/results.json
```

The 0.4.2 Orin results file is the baseline ("Stop latency within noise of 0.4.2").

## Not observable through the API

- Commit latency: no stored-at time on a History record and none in History health.
- Exact queue high-water: the writer keeps none; the summary gives the highest sampled `queue_depth`.
- A producer count independent of the History writer: the gate compares the writer's
  `accepted_count + overflow_count` with the store's sequence delta.
