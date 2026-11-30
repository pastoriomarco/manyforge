#!/usr/bin/env bash
# Latency suite runner (OD-441, plan S2.8 and SA.2): measures one release on
# this machine through its own workbench launcher and image, Mock lane,
# isolated (own container name, ROS domain 87 with LOCALHOST discovery, own
# state root), and writes a results file (machine, commit, figure, n,
# p50/p95/p99/max). compare_latency.py applies the budgets to a 0.3.1 and a
# 0.4.0 results file of the same machine. Nothing runs as root; every
# ManyForge process and every suite tool runs in a container of the release's
# image. Timing runs belong on an idle machine.
#
#   run-latency-suite.sh export <git ref> <dir>
#       git archive of <ref> from this checkout into <dir> (new), plus the
#       git-ignored .docker/ sources of this checkout when present (image
#       builds need them); records the commit in <dir>/.latency-source-commit.
#   run-latency-suite.sh image <tree> <image> [--pull]
#       The tree's own launcher: `compose-dev.sh pull` (the published image of
#       the tree's VERSION) with --pull, else `compose-dev.sh build`, tagged
#       <image> (never the live workbench's manyforge-ros-lyrical-full tag).
#   run-latency-suite.sh measure --tree <tree> --image <image> --label <release>
#       --out <new dir> [--samples 200] [--warmup 5] [--paths a,b]
#       [--condition unloaded|cpu_ordinary] [--machine <name>]
#       Starts the rig, generates the latency Scenarios into <tree>/examples,
#       runs tests/latency/latency_harness.py in the rig container, stops the
#       rig. Output: <out>/results.json, samples.jsonl, recorder.log,
#       host-before.txt, host-after.txt, runner.log.
#   run-latency-suite.sh engine --tree <0.4.0 tree> --image <image> --out <file>
#       [--machine <name>] [--samples 2000]
#       Builds program_engine_perf_reaction from the tree in the image (a
#       container of its own, MF_LATENCY_BUILD_JOBS jobs, default 4) and runs
#       it: the engine's in-process reaction figures.
#   run-latency-suite.sh compare <compare_latency.py arguments>
#
# Environment: MF_LATENCY_NETWORK=<docker network> runs the rig in that
# network instead of --network host (a machine with another workbench);
# MF_LATENCY_CPU_ONLY=1 adds --runtime runc -e NVIDIA_VISIBLE_DEVICES=void to
# every docker run (Thor and the Orin default to the nvidia runtime);
# MF_LATENCY_HARNESS_TIMEOUT_S (default 4 h); MANYFORGE_DEV_START_TIMEOUT_SECONDS
# and MANYFORGE_DEV_BUILD_JOBS pass through to the launcher.
set -euo pipefail
suite=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
: "${MF_LATENCY_HARNESS_TIMEOUT_S:=14400}"
domain=${MF_LATENCY_ROS_DOMAIN_ID:-87}
cpus=$(nproc)
: "${MF_LATENCY_RIG_CPU:=$((cpus - 1))}" "${MF_LATENCY_RIG_FIFO:=30}"
: "${MF_LATENCY_HOG_CPUS:=0-$((cpus - 3))}"
cpu_only_args=()
[[ ${MF_LATENCY_CPU_ONLY:-} != 1 ]] || cpu_only_args=(--runtime runc -e NVIDIA_VISIBLE_DEVICES=void)
usage() { sed -n '2,38p' "$0"; exit 2; }
mode=${1:-}; shift || true

case $mode in
  export)
    (( $# == 2 )) || usage
    ref=$1 dir=$2
    [[ ! -e $dir ]] || { echo "refusing: $dir exists" >&2; exit 2; }
    mkdir -p "$dir"
    git -C "$suite" archive "$ref" | tar -x -C "$dir"
    git -C "$suite" rev-parse "$ref^{commit}" > "$dir/.latency-source-commit"
    if [[ -d $suite/.docker ]]; then
      # Sources only: never build directories (they can be tens of GB).
      tar -C "$suite" --exclude='build' --exclude='*.o' -cf - .docker | tar -x -C "$dir"
    fi
    echo "exported $ref ($(cat "$dir/.latency-source-commit")) to $dir"
    exit 0 ;;
  image)
    (( $# >= 2 )) || usage
    tree=$(realpath "$1") image=$2 action=build
    [[ ${3:-} != --pull ]] || action=pull
    (cd "$tree" && MANYFORGE_DEV_IMAGE=$image timeout 14400 ./scripts/compose-dev.sh "$action")
    exit 0 ;;
  compare)
    exec python3 "$suite/tests/latency/compare_latency.py" "$@" ;;
  measure|engine) ;;
  *) usage ;;
esac

tree= image= label= out= samples= warmup=5 paths= condition=unloaded machine=$(hostname -s)
while (( $# )); do
  case $1 in
    --tree) tree=$(realpath "$2"); shift 2 ;;
    --image) image=$2; shift 2 ;;
    --label) label=$2; shift 2 ;;
    --out) out=$(realpath -m "$2"); shift 2 ;;
    --samples) samples=$2; shift 2 ;;
    --warmup) warmup=$2; shift 2 ;;
    --paths) paths=$2; shift 2 ;;
    --condition) condition=$2; shift 2 ;;
    --machine) machine=$2; shift 2 ;;
    *) usage ;;
  esac
done
[[ -n $tree && -n $image && -n $out ]] || usage
[[ ! -e $out ]] || { echo "refusing: $out exists (never mix runs)" >&2; exit 2; }
timeout 60 docker image inspect "$image" >/dev/null || { echo "image $image missing" >&2; exit 2; }
commit=$(cat "$tree/.latency-source-commit" 2>/dev/null || git -C "$tree" rev-parse HEAD 2>/dev/null || echo unknown)

# Every ROS environment the image provides, when present (as the build passes do).
ros_env='set +u; source /opt/ros/$ROS_DISTRO/setup.bash
  for f in /opt/manyforge/topic_based_ros2_control/install/setup.bash /opt/manyforge/xarm_description/install/setup.bash \
    /opt/manyforge/xarm_ws/install/local_setup.bash /opt/manyforge/venv/bin/activate; do [[ ! -f $f ]] || source $f; done; set -u'

if [[ $mode == engine ]]; then
  mkdir -p "$(dirname "$out")"
  build=$(dirname "$out")/.engine-build-$$
  mkdir -p "$build"
  trap 'rm -rf "$build"' EXIT
  timeout 7200 docker run --rm --name "mf-latency-engine-$$" "${cpu_only_args[@]}" \
    --user "$(id -u):$(id -g)" -e HOME=/tmp -e MANYFORGE_BUILD_DIR=/tmp/mfb \
    -v "$tree:/tree:ro" -v "$build:/build" -v "$(dirname "$out"):/out" "$image" bash -lc "$ros_env
      cmake -S /tree/manyforge_program_engine -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DMANYFORGE_PROGRAM_ENGINE_BUILD_TESTING=ON > /build/configure.log 2>&1 || { tail -20 /build/configure.log; exit 1; }
      cmake --build /build --parallel ${MF_LATENCY_BUILD_JOBS:-4} --target program_engine_perf_reaction \
        > /build/build.log 2>&1 || { tail -30 /build/build.log; exit 1; }
      taskset -c $MF_LATENCY_RIG_CPU /build/program_engine_perf_reaction --out /out/$(basename "$out") \
        --machine $machine --commit $commit --samples ${samples:-2000}"
  python3 "$suite/tests/latency/latency_results.py" "$out"
  exit 0
fi

# ------------------------------------------------------------------ measure
[[ -n $label ]] || usage
case $condition in
  unloaded) hogs= ;;
  cpu_ordinary) hogs=$MF_LATENCY_HOG_CPUS ;;
  *) echo "unknown condition $condition" >&2; exit 2 ;;
esac
safe=$(tr -c 'A-Za-z0-9_.\n-' '-' <<<"$label")
container=mf-latency-$safe
if [[ -z ${MF_LATENCY_NETWORK:-} ]] &&
    timeout 60 docker ps --filter label=manyforge.workbench-session --format '{{.Names}}' | grep -q .; then
  echo "refusing: a workbench is running on the host network (set MF_LATENCY_NETWORK)" >&2; exit 2
fi
timeout 60 docker ps -a --format '{{.Names}}' | grep -qx "$container" &&
  { echo "refusing: container $container exists" >&2; exit 2; }
mkdir -p "$out"
work=$out/.work state_root=$out/.work/state
mkdir -p "$work/bin" "$state_root"
exec > >(tee -a "$out/runner.log") 2>&1

host_facts() {  # informational, unprivileged
  {
    echo "date: $(date -Is)"; uname -a; echo "cpus: $cpus rig_cpu: $MF_LATENCY_RIG_CPU hogs: ${hogs:-none}"
    echo "nvpmodel: $(nvpmodel -q 2>/dev/null | tr '\n' ' ' || echo n/a)"
    for f in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do echo "$f $(cat "$f")"; done 2>/dev/null
    for z in /sys/class/thermal/thermal_zone*; do echo "$(cat "$z/type" 2>/dev/null) $(cat "$z/temp" 2>/dev/null)"; done
    echo "load: $(cat /proc/loadavg)"
    echo "containers:"; timeout 60 docker ps --format '  {{.Names}} {{.Image}} {{.Status}}'
    echo "release $label tree $tree commit $commit image $image $(timeout 60 docker image inspect -f '{{.Id}}' "$image")"
  } > "$1"
}
host_facts "$out/host-before.txt"

# The recorder, built in the release's image as the user.
timeout 1800 docker run --rm --name "$container-suitebuild" "${cpu_only_args[@]}" --user "$(id -u):$(id -g)" \
  -e HOME=/tmp -e MANYFORGE_BUILD_DIR=/tmp/mfb -v "$suite/tests/latency:/src:ro" -v "$work/bin:/out" \
  "$image" bash -lc "$ros_env
    cmake -S /src -B /tmp/b -DCMAKE_BUILD_TYPE=Release >/dev/null && cmake --build /tmp/b --parallel 4 >/dev/null &&
    cp /tmp/b/arrival_recorder /out/"

# A test-side docker wrapper adds the rig's arguments to the launcher's one
# `docker run ... --name <container>` call (and swaps its --network host for
# MF_LATENCY_NETWORK when set); every other call passes through.
real_docker=$(command -v docker)
cat > "$work/docker" <<EOF
#!/usr/bin/env bash
if [[ \${1:-} == run ]]; then
  shift
  extra=()
  [[ \${MF_LATENCY_CPU_ONLY:-} != 1 ]] || extra=(--runtime runc -e NVIDIA_VISIBLE_DEVICES=void)
  if printf '%s\n' "\$@" | grep -qx -- "$container"; then
    extra+=(--ulimit rtprio=99 -v "$work/bin:/opt/mf-latency/bin:ro" -v "$suite/tests/latency:/opt/mf-latency/src:ro")
    args=()
    while (( \$# )); do
      if [[ -n \${MF_LATENCY_NETWORK:-} && \$1 == --network && \${2:-} == host ]]; then
        args+=(--network "\$MF_LATENCY_NETWORK"); shift 2; continue
      fi
      args+=("\$1"); shift
    done
    set -- "\${args[@]}"
  fi
  exec "$real_docker" run "\${extra[@]}" "\$@"
fi
exec "$real_docker" "\$@"
EOF
chmod +x "$work/docker"

started=false
cleanup() {
  set +e
  if $started; then
    timeout 60 docker exec "$container" pkill -f latency_harness >/dev/null 2>&1
    (cd "$tree" && MANYFORGE_DEV_CONTAINER_NAME=$container timeout 600 ./scripts/compose-dev.sh stop >/dev/null 2>&1)
  fi
  # Launcher-kept copies in the run's own state root (bounded disk use).
  for d in "$state_root/evidence" "$state_root/previous-sessions"; do
    [[ ! -e $d ]] || { chmod -R u+w "$d"; rm -rf "$d"; }
  done
}
trap cleanup EXIT
trap 'exit 130' INT TERM

echo "$(date -Is) start $container ($label, $image, $condition)"
started=true
(cd "$tree" && PATH="$work:$PATH" MANYFORGE_DEV_IMAGE=$image MANYFORGE_DEV_CONTAINER_NAME=$container \
  MANYFORGE_DEV_RUNTIME_STATE_ROOT=$state_root ROS_DOMAIN_ID=$domain ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST \
  timeout $(( ${MANYFORGE_DEV_START_TIMEOUT_SECONDS:-900} + 300 )) ./scripts/compose-dev.sh start \
  > "$work/start.log" 2>&1) || { echo "start FAILED (see $work/start.log)"; tail -5 "$work/start.log"; exit 1; }
if [[ -n ${MF_LATENCY_NETWORK:-} ]]; then
  net=$(timeout 60 docker inspect -f '{{.HostConfig.NetworkMode}}' "$container")
  [[ $net == "$MF_LATENCY_NETWORK" ]] || { echo "$container network is '$net': refusing to measure"; exit 2; }
fi
echo "$(date -Is) $container up"

name=run-$$
set +e
timeout --kill-after=60 "$MF_LATENCY_HARNESS_TIMEOUT_S" docker exec -e "MF_SOURCE_COMMIT=$commit" "$container" \
  bash -lc "$ros_env
    python3 /opt/mf-latency/src/latency_scenarios.py /workspace >/dev/null &&
    python3 /opt/mf-latency/src/latency_harness.py --release $label --condition $condition \
      --samples ${samples:-200} --warmup $warmup ${paths:+--paths $paths} ${hogs:+--hog-cpus $hogs} \
      --recorder /opt/mf-latency/bin/arrival_recorder --rig-cpu $MF_LATENCY_RIG_CPU \
      --rig-fifo $MF_LATENCY_RIG_FIFO --machine $machine --commit $commit \
      --out /workspace/.latency-out/$name"
status=$?
set -e
(( status != 124 && status != 137 )) || echo "harness timed out after $MF_LATENCY_HARNESS_TIMEOUT_S s"
cp -a "$tree/.latency-out/$name/." "$out/" 2>/dev/null || echo "no harness output"
rm -rf "$tree/.latency-out/$name" "$tree"/examples/latency_*.scenario
host_facts "$out/host-after.txt"
echo "$(date -Is) harness exited $status; results: $out/results.json"
exit $(( status == 0 ? 0 : 1 ))
