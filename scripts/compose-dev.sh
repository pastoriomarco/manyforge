#!/usr/bin/env bash
# One supported D0 development workbench: explicit start/status/stop, exact
# backend-owned scenario activation, and Vite HMR. It never runs qualification,
# tests, sanitizers, release packaging, or Stop-proof generation.
# `run` starts the prebuilt manyforge image instead (Dockerfile.manyforge): the
# same serve path, with nothing built and Composer serving the GUI on 9000.
# Users reach `run`, `status`, `stop`, `logs` and `collect` through ../manyforge, which
# maps its product variable names onto the MANYFORGE_DEV_* names read here.

set -euo pipefail
# Runtime journals refuse group/other-writable directories; create every host
# directory owner-writable only, whatever the caller's umask.
umask 0022
repo_root=$(cd "$(dirname "$0")/.." && pwd)
container_name=${MANYFORGE_DEV_CONTAINER_NAME:-manyforge-development-workbench}
[[ "$container_name" =~ ^[a-zA-Z0-9][a-zA-Z0-9_.-]*$ ]] || { echo "Invalid Docker container name" >&2; exit 64; }
image=${MANYFORGE_DEV_IMAGE:-${MANYFORGE_ROS_FULL_IMAGE:-manyforge-ros-lyrical-full}}
cache_base=${MANYFORGE_DEV_CACHE_BASE:-"$repo_root/.manyforge-dev"}
runtime_root=${MANYFORGE_DEV_RUNTIME_STATE_ROOT:-"$cache_base/runtime/$container_name"}
project=
bootstrap_project=
ros2_control=true
started_container=false
starter_name="$container_name-container-starter"
starter_id=
starter_workbench_args=()
stopped_container_receipt=
operator_instance=${MANYFORGE_DEV_LAUNCH_INSTANCE_ID:-}
operator_digest=${MANYFORGE_DEV_LAUNCH_INPUT_DIGEST:-}
operator_mode=false
# true for `run`: the prebuilt manyforge image, not the source checkout.
product=false
product_image_override=false
# What status and stop messages call this installation (./manyforge sets it).
display_name=${MANYFORGE_DEV_DISPLAY_NAME:-Development workbench}
container_ref=${MANYFORGE_DEV_EXPECTED_CONTAINER_ID:-$container_name}
# The image ID, read once (prepare_native_build, or `run` when present).
image_id=

helper_image_id=

# Emit one length-prefixed record for scripts.lib.launcher_helper stdin.
emit_helper_block() {
  local name=$1 data=$2 byte_len
  byte_len=$(LC_ALL=C printf '%s' "$data" | wc -c)
  printf '%s %d\n' "$name" "$byte_len"
  printf '%s' "$data"
}

# Resolve the local image ID required for throwaway helper containers (OD-542).
# No host-Python fallback: fail fast with pull guidance if absent.
require_helper_image() {
  if [[ -n "$helper_image_id" ]]; then
    return 0
  fi
  if [[ -n ${image_id:-} ]]; then
    helper_image_id=$image_id
    return 0
  fi
  helper_image_id=$(docker image inspect -f '{{.Id}}' "$image" 2>/dev/null) || {
    echo "ManyForge image is unavailable locally: $image" >&2
    echo "Pull it first with: docker pull $image" >&2
    [[ "$display_name" != ManyForge ]] ||
      echo "or name the image that ran: MANYFORGE_IMAGE=<image reference> ./manyforge ..." >&2
    return 69
  }
}

# The helpers of an existing container run in its own image: `run <reference>`
# starts another image than the default one, which may not be here.
use_container_image() {
  helper_image_id=$(docker inspect -f '{{.Image}}' "$container_ref" 2>/dev/null) || helper_image_id=
}

# Run scripts.lib.launcher_helper inside one isolated throwaway container
# (--network none, --read-only, only explicitly mounted host paths).
# Usage: run_helper_container [docker_extra_args...] -- <launcher_helper_args...>
run_helper_container() {
  require_helper_image || return $?
  local -a docker_args=(
    --rm --init --user "$(id -u):$(id -g)"
    --network none --read-only --security-opt no-new-privileges
    --entrypoint python3
    -e HOME=/tmp -e PYTHONDONTWRITEBYTECODE=1
  )
  if [[ "$product" != true && "$display_name" != ManyForge ]]; then
    docker_args+=(-v "$repo_root:/workspace:ro" -w /workspace)
  else
    docker_args+=(-w /workspace)
  fi
  while (($#)); do
    if [[ "$1" == -- ]]; then
      shift
      break
    fi
    docker_args+=("$1")
    shift
  done
  docker run "${docker_args[@]}" "$helper_image_id" -m scripts.lib.launcher_helper "$@"
}

# OD-543: single launcher constant for the highest RT priority ManyForge
# configures (ros2_control_node stock default 50 and Isaac lane setting 50;
# enforced <= 90 by test_od543_rtprio_constant_covers_every_configured_thread_priority).
readonly rtprio_limit=50

if [[ -n "$operator_instance" ]]; then
  operator_mode=true
  [[ "$operator_instance" != . && "$operator_instance" != .. && "$operator_instance" != */* && "$operator_instance" != *\\* ]] || { echo "Invalid operator instance path" >&2; exit 64; }
  [[ "$operator_digest" =~ ^[0-9a-f]{64}$ ]] || { echo "Invalid operator input digest" >&2; exit 64; }
  [[ "$image" =~ ^sha256:[0-9a-f]{64}$ ]] || { echo "Operator requires an explicit full image ID" >&2; exit 64; }
fi

# One container inspection: sets `inspect` (the JSON) and `running` (State.Running).
# In operator mode refuses a foreign or changed container (pure bash, OD-542).
inspect_owned() {
  local out fields actual_id actual_image actual_instance actual_digest
  out=$(docker inspect --format '{{json .}}{{"\n"}}{{.State.Running}}|{{.Id}}|{{.Image}}|{{index .Config.Labels "manyforge.launch-input-digest"}}|{{index .Config.Labels "manyforge.launch-instance"}}' "$container_ref") || return $?
  inspect=${out%%$'\n'*}
  fields=${out#*$'\n'}
  # The instance label is last: a "|" in it cannot shift the other fields.
  IFS='|' read -r running actual_id actual_image actual_digest actual_instance <<<"$fields"
  if [[ "$operator_mode" == true ]]; then
    local expected_id=${MANYFORGE_DEV_EXPECTED_CONTAINER_ID:-}
    if { [[ -n "$expected_id" && "$actual_id" != "$expected_id" ]]; } ||
       [[ "$actual_image" != "$image" ]] ||
       [[ "$actual_instance" != "$operator_instance" ]] ||
       [[ "$actual_digest" != "$operator_digest" ]]; then
      echo "Refusing foreign or changed operator container" >&2
      return 1
    fi
  fi
}

assert_owned_container() {
  [[ "$operator_mode" == true ]] || return 0
  local inspect running
  inspect_owned
}

operator_status() {
  local require_ready=${1:-false}
  local inspect running current code
  # One inspection: the ownership check, the running state and the output.
  inspect_owned || return $?
  current=null
  code=69
  if [[ "$running" == true ]]; then
    # `run --project`: ready also requires that Scenario to be current.
    if current=$(docker exec "$container_ref" python3 scripts/dev-workbench.py status --operator-runtime --composer-port 9000 ${project:+--project "$project"}); then
      code=0
    else
      code=$?
      [[ -n "$current" ]] || current=null
    fi
    docker exec "$container_ref" python3 -m scripts.lib.launcher_helper operator-status "$inspect" "$current" || return $?
  else
    run_helper_container -- operator-status "$inspect" "$current" || return $?
  fi
  if [[ "$require_ready" == true ]]; then
    return "$code"
  fi
  return 0
}

frontend_ready() {
  docker exec "$container_ref" python3 -c \
    'import socket; socket.create_connection(("127.0.0.1", 3000), timeout=0.5).close()' \
    >/dev/null 2>&1
}

# The workbench has written the session's ROS configuration and is waiting
# for its own Zenoh router (it asks only when Zenoh is the effective
# middleware). The router gets that session's settings (router.env: generated
# or rmw_zenoh's default configuration). Join only that container's PID
# namespace: its init owns the lifetime even on abrupt shutdown. The daemon
# keeps the exec'ing shell's PID.
# The router needs only ROS, not the image's build-tree entrypoint, which
# refuses a build root this user cannot write.
start_zenoh_router() {
  local discovery="$runtime_root/current/ros-discovery"
  docker run -d --rm --name "$container_name-zenoh-$session_id" \
    --network host --pid=container:"$container_ref" --user "$(id -u):$(id -g)" \
    --log-opt max-size=50m --log-opt max-file=3 \
    --env HOME=/tmp --env-file "$discovery/router.env" \
    -v "$discovery/router.pid:/tmp/router.pid" \
    --entrypoint /bin/bash "$image_id" \
    -ec 'source /opt/ros/lyrical/setup.bash; echo "$$" > /tmp/router.pid; exec /opt/ros/lyrical/lib/rmw_zenoh_cpp/rmw_zenohd' >/dev/null
}

# With discovery listed_hosts, one ready-to-use folder per listed host.
print_peer_kits() {
  local kit
  for kit in "$runtime_root/current/ros-discovery/peer-kits"/*/; do
    [[ -d "$kit" ]] || continue
    echo "ROS peer kit for $(basename "$kit"): ${kit%/} (copy it to that machine; source ros.env.sh there)"
  done
}

# Follows the container's standard output until serve prints its ready
# line (dev-workbench.py _report_ready: one JSON object, indent 2, whose
# top-level `ready` is true), until $1 (in SECONDS) or until the output ends.
# Returns 0 ready, 1 timed out, 2 output ended (the container stopped).
wait_for_ready_line() {
  local deadline=$1 log_fd log_pid line remaining result=1 in_object=false ready=false
  exec {log_fd}< <(docker logs --follow "$container_ref" 2>/dev/null)
  log_pid=$!
  while remaining=$((deadline - SECONDS)); ((remaining > 0)); do
    if IFS= read -r -t "$remaining" -u "$log_fd" line; then
      :
    else
      # A status above 128 is the timeout; anything else is the end.
      (($? > 128)) || result=2
      break
    fi
    case "$line" in
      manyforge-zenoh-router-required)
        if ! start_zenoh_router; then
          echo "Could not start the cell's Zenoh router" >&2
          result=2
          break
        fi ;;
      # The prebuilt image prints each start-up phase as serve reaches it.
      '{"startup_phase":'*)
        [[ "$product" != true ]] || echo "  $(docker exec -i "$container_ref" python3 -m scripts.lib.launcher_helper startup-progress <<<"$line")" ;;
      '{') in_object=true ready=false ;;
      '  "ready": true,') ready=$in_object ;;
      '}') [[ "$ready" != true ]] || { result=0; break; }
           in_object=false ;;
    esac
  done
  kill "$log_pid" 2>/dev/null || true
  exec {log_fd}<&-
  return "$result"
}

cleanup_failed_start() {
  result=$?
  if [[ $result -ne 0 && "$started_container" == true && "$operator_mode" == true ]]; then
    # G owns the Sim. Keep this exact ROS client available for its cleanup;
    # G then calls the same evidence-preserving stop path below.
    operator_status || true
  elif [[ $result -ne 0 && "$started_container" == true ]]; then
    stop_with_evidence || true
  elif [[ $result -ne 0 && -n "$starter_id" ]]; then
    stop_container_starter || true
  fi
  exit "$result"
}
trap cleanup_failed_start EXIT

usage() {
  echo "Usage: $0 build | pull [<image reference>] | build-native | start [--project <scenario-project-folder> | --bootstrap-project <first-ros-scenario-folder>] | run [--project <scenario-project-folder>] [<manyforge image reference> | sha256:<digest>] | status | stop [--keep-evidence] | logs [<docker logs option>...] | collect [--start <application start id> | --last] [--out <file.tar.gz>] [--max-bytes <bytes>] | collect --list" >&2
}

# The native build container's image, image-keyed cache, identity, build and
# ROS settings, and source/cache mounts; the serve container uses the same.
prepare_native_build() {
  [[ -n "$image_id" ]] || image_id=$(docker image inspect -f '{{.Id}}' "$image" 2>/dev/null) || {
    echo "Development image is unavailable: $image" >&2
    echo "Get it once with: ./scripts/compose-dev.sh pull (published image) or ./scripts/compose-dev.sh build (from source)" >&2
    return 69
  }
  helper_image_id=$image_id
  image_key=${image_id#sha256:}
  cache_root="$cache_base/images/$image_key"
  # The full ROS image has its own development UID. Keep all bind-mounted
  # writes with the launching user's ownership, including npm/ROS caches.
  local directory variable
  local -a writable=("$repo_root" "$cache_root" "$cache_root/build" "$cache_root/home")
  if [[ "$product" == true ]]; then
    # The prebuilt image holds the programs and the built GUI; only its home
    # and the empty-startup package cache are host directories.
    writable=("$cache_root/home" "$cache_root/repository-bootstrap-package")
    mkdir -p "${writable[@]}"
  else
    mkdir -p "$cache_root/build" "$cache_root/home" "$cache_root/node_modules"
  fi
  for directory in "${writable[@]}"; do
    if [[ ! -w "$directory" ]]; then
      echo "ROS workbench requires a writable host-owned directory: $directory" >&2
      return 69
    fi
  done
  # Fast DDS's built-in default here is UDPv4. A process killed
  # after a hang leaves its SHM port behind; long-lived participants (the
  # execution host) keep writing into the unlinked old port, so a
  # replacement that reuses its participant id never receives their
  # requests. An explicit value is kept. rmw_fastrtps
  # always adds SHM under ROS_AUTOMATIC_DISCOVERY_RANGE=LOCALHOST.
  export FASTDDS_BUILTIN_TRANSPORTS="${FASTDDS_BUILTIN_TRANSPORTS-UDPv4}"
  native_container=(--network host --init --user "$(id -u):$(id -g)" --env HOME=/runner/home)
  [[ "$product" == true ]] || native_container+=(
    -e MANYFORGE_DEV_BUILD_JOBS="${MANYFORGE_DEV_BUILD_JOBS:-}" --env MANYFORGE_BUILD_DIR=/runner/build)
  # Preserve explicitly configured DDS and build inputs. The image entrypoint owns
  # ROS/venv setup; this launcher neither sources a topology nor picks peers.
  for variable in ROS_DOMAIN_ID RMW_IMPLEMENTATION ROS_AUTOMATIC_DISCOVERY_RANGE \
      ROS_STATIC_PEERS FASTRTPS_DEFAULT_PROFILES_FILE FASTDDS_DEFAULT_PROFILES_FILE \
      FASTDDS_BUILTIN_TRANSPORTS \
      ROS_DISCOVERY_SERVER ROS_SUPER_CLIENT CYCLONEDDS_URI \
      ZENOH_ROUTER_CONFIG_URI ZENOH_SESSION_CONFIG_URI ZENOH_CONFIG_OVERRIDE \
      MANYFORGE_ROS2_CONTROL_BUILD_TESTING MANYFORGE_ROS_DEPENDENCY_SETUP_SCRIPTS; do
    if [[ -v "$variable" ]]; then
      native_container+=(--env "$variable")
    fi
  done
  if [[ "$product" == true ]]; then
    native_container+=(-v "$cache_root/home:/runner/home"
      -v "$cache_root/repository-bootstrap-package:/runner/repository-bootstrap-package")
    return 0
  fi
  native_container+=(-v "$repo_root:/workspace" -v "$cache_root:/runner" -w /workspace
    -v "$cache_root/node_modules:/workspace/manyforge_composer/frontend/node_modules")
}

# The native build step (python3 scripts/dev-workbench.py build). It runs
# before any readiness deadline; serve only checks the built artifacts. Build
# output streams to stderr, keeping stdout for the command result.
run_native_build() {
  local build_args=(build)
  # Operator mode serves the built GUI from Composer (no Vite): build it from
  # the mounted source unless an explicit static dir is given.
  [[ "$operator_mode" != true || -n ${MANYFORGE_DEV_COMPOSER_STATIC_DIR:-} ]] || build_args+=(--frontend)
  docker run --rm "${native_container[@]}" "$image_id" python3 scripts/dev-workbench.py "${build_args[@]}" >&2 || {
    echo "Native build failed; the development workbench was not started." >&2
    return 69
  }
}

# OD-214: wait for the starter's socket-ready event or the end of its output.
wait_for_container_starter() {
  local log_fd log_pid line ready=false
  exec {log_fd}< <(exec docker logs --follow "$starter_id" 2>/dev/null)
  log_pid=$!
  while IFS= read -r -u "$log_fd" line; do
    if [[ "$line" == "manyforge_container_starter ready" ]]; then
      ready=true
      break
    fi
  done
  kill "$log_pid" 2>/dev/null || true
  exec {log_fd}<&-
  wait "$log_pid" 2>/dev/null || true
  [[ "$ready" == true ]]
}

build_handeye_image() {
  docker build --file "$repo_root/manyforge_handeye/Dockerfile" \
    --build-arg "MANYFORGE_ROS_IMAGE=$image" \
    --tag "manyforge-handeye:$(<"$repo_root/VERSION")" "$repo_root"
}

ensure_handeye_image() {
  local version selected_version target published
  version=$(<"$repo_root/VERSION") || return
  if [[ "$product_image_override" == true ]]; then
    selected_version=$(docker image inspect -f '{{index .Config.Labels "org.opencontainers.image.version"}}' "$image_id") || return
    if [[ "$selected_version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
      version=$selected_version
    fi
  fi
  target="manyforge-handeye:$version"
  if docker image inspect "$target" >/dev/null 2>&1; then
    return 0
  fi
  if [[ "$product" == true || "$operator_mode" == true ]]; then
    published="ghcr.io/pastoriomarco/$target"
    docker pull "$published" >&2 && docker image tag "$published" "$target"
  else
    build_handeye_image >&2
  fi
}

# OD-344: use the same local image and UID as the workbench, with the Docker
# socket only in this network-isolated sidecar. The host sees just its Unix socket.
start_container_starter() {
  local docker_socket=${MANYFORGE_DEV_DOCKER_SOCKET:-/var/run/docker.sock}
  local docker_group starter_root engine_root workbench_root mesh_store root
  local -a mounts=() arguments=()
  docker_group=$(stat -Lc %g "$docker_socket") || {
    echo "Docker socket unavailable: $docker_socket" >&2
    return 69
  }
  starter_root=$(realpath -m "$cache_base/container-starter/$container_name") || return 69
  engine_root=$(realpath -m "$cache_base/engines") || return 69
  workbench_root=$(realpath -m "$runtime_root") || return 69
  mesh_store="$workbench_root/current/artifacts/raw-artifacts/sha256"
  mkdir -p "$starter_root/socket" "$starter_root/configuration" "$engine_root" || return 69
  # The socket folder has one short path in the starter and the workbench alike:
  # a Unix socket path is limited to 107 bytes, and the host cache path may be longer.
  mounts+=(-v "$starter_root/socket:/run/manyforge-container-starter")
  for root in "$starter_root/configuration" "$engine_root"; do
    mounts+=(-v "$root:$root")
  done
  [[ "$product" == true ]] || mounts+=(-v "$repo_root:/workspace:ro")
  arguments=(--socket /run/manyforge-container-starter/starter.sock --engine-root "$engine_root"
    --configuration-root "$starter_root/configuration" --container-user "$(id -u):$(id -g)"
    --mesh-store "$mesh_store")
  for root in "${model_roots[@]}"; do
    arguments+=(--model-root "$root")
  done
  # The session's ROS folder (start preparation created it; the workbench
  # writes it after this start), read at each container creation.
  mounts+=(-v "$workbench_root/current/ros-discovery:$workbench_root/current/ros-discovery:ro")
  arguments+=(--ros-discovery "$workbench_root/current/ros-discovery")
  starter_id=$(docker run --detach --rm --name "$starter_name" --network none --init \
    --user "$(id -u):$(id -g)" --group-add "$docker_group" \
    --label "manyforge.container-starter-of=$container_name" \
    --security-opt no-new-privileges:true --log-opt max-size=10m --log-opt max-file=2 \
    --entrypoint python3 -e PYTHONDONTWRITEBYTECODE=1 \
    -v "$docker_socket:/var/run/docker.sock" "${mounts[@]}" -w /workspace \
    "$image_id" -m manyforge_container_starter "${arguments[@]}") || {
    echo "The container starter did not start." >&2
    return 69
  }
  if ! wait_for_container_starter; then
    echo "The container starter exited before its socket was ready." >&2
    return 69
  fi
  starter_workbench_args=(-v "$starter_root/socket:/run/manyforge-container-starter"
    -e MANYFORGE_CONTAINER_STARTER_SOCKET=/run/manyforge-container-starter/starter.sock)
}

# The workbench retires its components first. Stopping the sidecar does not
# stop any containers it launched, including on an unexpected disconnect.
stop_container_starter() {
  local id=$starter_id record owner
  if [[ -z "$id" ]]; then
    record=$(docker inspect --format '{{.Id}} {{index .Config.Labels "manyforge.container-starter-of"}}' \
      "$starter_name" 2>/dev/null) || return 0
    read -r id owner <<<"$record"
    [[ -n "$id" && "$owner" == "$container_name" ]] || return 0
  fi
  # Outlast the starter's 10 s child-stop grace and leave time for removal.
  docker stop --time 15 "$id" >/dev/null || {
    echo "Failed to stop the container starter $starter_name." >&2
    return 69
  }
  starter_id=
}

stop_with_evidence() {
  assert_owned_container || return $?
  # The Manager's stop sequence has no time limit of its own (OD-187): the
  # Halt, then each listed process and the execution host until it exits (the
  # host gives each driver process group up to 10 s after its SIGINT), then
  # the Manager's own records. A second SIGTERM to the workbench is passed on
  # and forces it. These 30 s are the outer end: Docker then kills every process
  # that is left, and the next start reports the shutdown as unverified.
  if ! docker stop --time 30 "$container_ref" >/dev/null; then
    echo "Failed to stop the development workbench; no evidence was copied." >&2
    return 69
  fi

  local running
  if ! running=$(docker inspect -f '{{.State.Running}}' "$container_ref"); then
    echo "Could not verify that the development workbench stopped; no evidence was copied." >&2
    return 69
  fi
  if [[ "$running" != false ]]; then
    echo "$display_name is still running; no evidence was copied." >&2
    return 69
  fi

  local starter_status=0
  stop_container_starter || starter_status=$?
  if ! capture_stopped_container; then
    enforce_retained_limit || true
    return 69
  fi
  return "$starter_status"
}

# The container's runtime state mount, resolved; empty without one (pure bash, OD-542).
container_state_mount() {
  local raw line count=0 found=
  raw=$(docker inspect --format '{{range .Mounts}}{{if and (eq .Type "bind") (eq .Destination "/tmp/manyforge-state")}}{{.Source}}{{"\n"}}{{end}}{{end}}' "$container_ref") || return $?
  while IFS= read -r line; do
    [[ -n "$line" ]] || continue
    ((count += 1))
    if ((count > 1)); then
      echo "Ambiguous runtime state mount" >&2
      return 1
    fi
    found=$line
  done <<<"$raw"
  [[ -z "$found" ]] || found=$(realpath "$found") || return $?
  printf '%s\n' "$found"
}

# Pure-bash check whether runtime_root sits directly inside $cache_base/runtime.
is_default_runtime_root() {
  local target=$1 parent_dir default_dir
  [[ -z ${MANYFORGE_DEV_RUNTIME_STATE_ROOT:-} ]] || return 1
  parent_dir=$(dirname "$(realpath -m "$target")")
  default_dir=$(realpath -m "$cache_base/runtime")
  [[ "$parent_dir" == "$default_dir" ]]
}

# The 0.4.2 rotation rule: evidence rotation is skipped only while a running
# container binds this state folder (or one that contains it), or when that
# cannot be inspected; not whenever any container runs.
state_root_in_use() {
  local root running source sources
  root=$(realpath -m "$1")
  running=$(docker container ls --filter status=running --filter status=paused --filter status=restarting \
    --quiet --no-trunc) || return 0
  [[ -n "$running" ]] || return 1
  local -a running_ids
  mapfile -t running_ids <<<"$running"
  sources=$(docker inspect --format '{{range .Mounts}}{{if eq .Type "bind"}}{{.Source}}{{"\n"}}{{end}}{{end}}' \
    "${running_ids[@]}") || return 0
  while IFS= read -r source; do
    [[ -n "$source" ]] || continue
    source=$(realpath -m "$source")
    if [[ "$source" == / || "$source" == "$root" || "$root" == "$source"/* || "$source" == "$root"/* ]]; then
      return 0
    fi
  done <<<"$sources"
  return 1
}

capture_stopped_container() {
  local mounted_root timestamp evidence_root evidence_path inspect_format kind
  [[ $(docker inspect -f '{{.State.Running}}' "$container_ref") == false ]] || {
    echo "Container $container_ref is not confirmed stopped; capture/removal refused" >&2; return 69;
  }
  mounted_root=$(container_state_mount) || return 69
  if [[ -z "$mounted_root" ]]; then
    echo "Cannot capture stopped container without its /tmp/manyforge-state mount." >&2
    echo "Container is stopped and retained: $container_ref; manually export or explicitly remove after investigation." >&2
    return 69
  fi
  timestamp=$(date -u +%Y%m%dT%H%M%SZ.%N)
  evidence_root="$mounted_root/evidence"
  kind=console_tail
  evidence_path="$evidence_root/$timestamp"
  if [[ -e "$evidence_path" ]]; then
    echo "Container is stopped, capture failed, container retained: $container_ref; destination exists: $evidence_path" >&2
    return 69
  fi
  # This summary is also the approved failed-capture receipt; write it FIRST.
  inspect_format='{"container_id":{{json .Id}},"manyforge_export_kind":"'"$kind"'","image":{{json .Image}},"mounts":{{json .Mounts}},'
  inspect_format+='"state":{"status":{{json .State.Status}},"running":{{json .State.Running}},'
  inspect_format+='"exit_code":{{json .State.ExitCode}},"finished_at":{{json .State.FinishedAt}}}}'
  if ! inspect_raw=$(docker inspect --format "$inspect_format" "$container_ref"); then
    echo "Could not inspect the stopped-container capture." >&2
    echo "Container is stopped, capture failed, container retained: $container_ref; manually export or explicitly remove after investigation" >&2
    return 69
  fi
  inspect_len=$(LC_ALL=C printf '%s' "$inspect_raw" | wc -c)
  local -a helper_mounts=(-i -v "$mounted_root:$mounted_root")
  local -a helper_args=(stop-capture --state-root "$mounted_root" --timestamp "$timestamp")
  if state_root_in_use "$mounted_root"; then
    echo "WARNING ManyForge retention skipped: state root has another live user or inspection failed" >&2
  else
    helper_args+=(--rotate)
    if is_default_runtime_root "$mounted_root"; then
      local default_roots
      default_roots=$(realpath -m "$cache_base/runtime")
      helper_mounts+=(-v "$default_roots:$default_roots")
      helper_args+=(--default-roots "$default_roots")
    fi
    if [[ -n ${MANYFORGE_DEV_SITE_SETTINGS:-} && -f "$MANYFORGE_DEV_SITE_SETTINGS" ]]; then
      local site_dir
      site_dir=$(dirname "$MANYFORGE_DEV_SITE_SETTINGS")
      helper_mounts+=(-v "$site_dir:$site_dir:ro")
      helper_args+=(--site-settings "$MANYFORGE_DEV_SITE_SETTINGS")
    fi
  fi
  if ! {
    printf '%d\n' "$inspect_len"
    printf '%s' "$inspect_raw"
    if docker logs --timestamps "$container_ref" 2>&1; then
      printf '\n__MANYFORGE_LOGS_EOF_OK__\n'
    fi
  } | run_helper_container "${helper_mounts[@]}" -- "${helper_args[@]}" >/dev/null; then
    echo "Could not capture stopped container. Partial evidence: $evidence_root" >&2
    echo "Container is stopped, capture failed, container retained: $container_ref; manually export or explicitly remove after investigation" >&2
    return 69
  fi
  [[ $(docker inspect -f '{{.State.Running}}' "$container_ref") == false ]] || return 69
  if ! docker rm "$container_ref" >/dev/null; then
    echo "Evidence was preserved at $evidence_path, but the stopped container could not be removed." >&2
    return 69
  fi
  echo "Evidence preserved at $evidence_path"
  [[ -z "$mounted_root" ]] || stopped_container_receipt="$evidence_path/docker-inspect.json"
}

enforce_retained_limit() {
  local current=$container_ref current_id ids candidates older mode legacy_evidence
  current_id=$(docker inspect --format '{{.Id}}' "$current") || return 69
  ids=$(docker container ls --all --filter label=manyforge.dev.ros2-control --quiet --no-trunc) || return 69
  [[ -n "$ids" ]] || return 0
  local -a stopped_ids
  mapfile -t stopped_ids <<<"$ids"
  legacy_evidence=${MANYFORGE_DEV_EVIDENCE_ROOT:-$cache_base/evidence}
  candidates=$(docker inspect "${stopped_ids[@]}" | run_helper_container -i -- retained "$repo_root" \
    --current-id "$current_id" --legacy-evidence "$legacy_evidence") || return 69
  while read -r older mode; do
    [[ -n "$older" ]] || continue
    # Requalify the actual stopped occurrence immediately before retrying it.
    [[ $(docker inspect "$older" | run_helper_container -i -- retained "$repo_root" \
      --current-id "$current_id" --legacy-evidence "$legacy_evidence") == "$older $mode" ]] || continue
    container_ref=$older
    if capture_stopped_container; then
      echo "Retried older retained container $older once; capture succeeded and container was removed" >&2
    elif [[ "$mode" == mounted && $(docker inspect -f '{{.State.Running}}' "$older") == false ]]; then
      if docker rm "$older" >/dev/null; then
        echo "WARNING ManyForge older retained container $older removed after one failed capture retry; persistent state remains, console capture failed" >&2
      else
        echo "WARNING ManyForge could not remove older retained container $older after retry" >&2
      fi
    else
      echo "WARNING ManyForge kept legacy container $older: failed retry may hold its only console trace; manually export or explicitly remove after investigation" >&2
    fi
    container_ref=$current
  done <<<"$candidates"
}

# Collect Docker state needed by start-prep without exposing docker.sock to the
# helper container (OD-542).
emit_start_prep_stdin() {
  local root=$1
  local running running_json=
  running=$(docker container ls --filter status=running --filter status=paused --filter status=restarting \
    --quiet --no-trunc) || return $?
  if [[ -n "$running" ]]; then
    local -a running_ids
    mapfile -t running_ids <<<"$running"
    running_json=$(docker inspect "${running_ids[@]}") || return $?
    emit_helper_block running_inspect "$running_json"
  fi
  local marker_file="$root/current/session.json"
  if [[ -f "$marker_file" && ! -L "$marker_file" ]]; then
    local prev_cid prev_sid all_ids prev_inspect older_live session_all
    prev_cid=$(sed -nE 's/.*"container_id"[[:space:]]*:[[:space:]]*"([0-9a-f]{64})".*/\1/p' "$marker_file" | head -n 1 || true)
    prev_sid=$(sed -nE 's/.*"session_id"[[:space:]]*:[[:space:]]*"([0-9a-f]{32})".*/\1/p' "$marker_file" | head -n 1 || true)
    if [[ -n "$prev_cid" ]]; then
      if prev_inspect=$(docker inspect --format '{{json .}}' "$prev_cid" 2>/dev/null); then
        emit_helper_block prev_inspect_id "$prev_cid"
        emit_helper_block prev_inspect "$prev_inspect"
      else
        emit_helper_block prev_inspect_id "$prev_cid"
        emit_helper_block prev_inspect ""
        if all_ids=$(docker container ls --all --quiet --no-trunc 2>/dev/null); then
          emit_helper_block all_container_ids "$all_ids"
        fi
      fi
    fi
    if [[ -n "$prev_sid" ]]; then
      if older_live=$(docker ps --quiet --no-trunc --filter "label=manyforge.workbench-session=$prev_sid" 2>/dev/null); then
        emit_helper_block older_session_id "$prev_sid"
        emit_helper_block older_session_live "$older_live"
      else
        emit_helper_block older_session_id "$prev_sid"
        emit_helper_block older_session_live "__FAIL__"
      fi
      # Every container of the session, running or stopped: none proves that a
      # start which failed before its container existed never ran a process.
      if session_all=$(docker ps --all --quiet --no-trunc --filter "label=manyforge.workbench-session=$prev_sid" 2>/dev/null); then
        emit_helper_block session_containers "$session_all"
      else
        emit_helper_block session_containers "__FAIL__"
      fi
    fi
  fi
}

command=${1:-}
if [[ -n "$command" ]]; then
  shift
fi
if [[ "$command" == run ]]; then
  [[ "$operator_mode" != true ]] || { usage; exit 64; }
  start_args=()
  reference=
  while (($#)); do
    case "$1" in
      --project)
        [[ $# -ge 2 ]] || { usage; exit 64; }
        start_args+=(--project "$2")
        shift 2
        ;;
      -*) usage; exit 64 ;;
      *)
        [[ -z "$reference" ]] || { usage; exit 64; }
        reference=$1
        shift
        ;;
    esac
  done
  # The prebuilt manyforge image GitHub builds from this repository
  # (.github/workflows/manyforge-image.yml): this release's tag by default, or
  # an explicit reference or digest. Pulled once when absent.
  published=ghcr.io/pastoriomarco/manyforge
  [[ -z "$reference" ]] || product_image_override=true
  image=${reference:-$published:$(<"$repo_root/VERSION")}
  [[ $image != sha256:* ]] || image=$published@$image
  image_id=$(docker image inspect -f '{{.Id}}' "$image" 2>/dev/null) || docker pull "$image" >&2
  product=true
  command=start
  set -- "${start_args[@]}"
fi
case "$command" in
  build)
    (($# == 0)) || { usage; exit 64; }
    # The full ROS Lyrical image: ManyForge toolchain, ROS base (built from
    # source by default; MANYFORGE_ROS_BASE=apt uses NVIDIA's mirror)
    # and xArm driver. With the apt base, Jetson hosts use NVIDIA's JetPack suite.
    suite=noble
    [[ ! -e /etc/nv_tegra_release ]] || suite=noble-jetpack
    "$repo_root/scripts/setup-docker.sh" --prepare-only
    MANYFORGE_ROS_FULL_IMAGE="$image" \
      NVIDIA_ISAAC_ROS_RELEASE_SUITE="${NVIDIA_ISAAC_ROS_RELEASE_SUITE:-$suite}" \
      docker compose -f "$repo_root/docker-compose.yaml" --profile ros-full build ros-jazzy-full
    build_handeye_image
    echo "Built $image. Start the workbench with: $0 start"
    ;;
  pull)
    (($# <= 1)) || { usage; exit 64; }
    # The reference ROS image that GitHub builds from this repository
    # (.github/workflows/ros-image.yml): this release's tag by default, or an
    # explicit reference or digest. It replaces the local image `start` runs.
    published=ghcr.io/pastoriomarco/manyforge-ros
    reference=${1:-$published:$(<"$repo_root/VERSION")}
    [[ $reference != sha256:* ]] || reference=$published@$reference
    docker pull "$reference"
    docker image tag "$reference" "$image"
    echo "Pulled $reference as $image. Start the workbench with: $0 start"
    ;;
  build-native)
    (($# == 0)) || { usage; exit 64; }
    prepare_native_build || exit $?
    run_native_build || exit $?
    echo "Native build complete."
    ;;
  start)
    while (($#)); do
      case "$1" in
        --project)
          [[ $# -ge 2 ]] || { usage; exit 64; }
          project=$2
          shift 2
          ;;
        --bootstrap-project)
          [[ $# -ge 2 ]] || { usage; exit 64; }
          bootstrap_project=$2
          shift 2
          ;;
        *) usage; exit 64 ;;
      esac
    done
    if [[ -n "$bootstrap_project" && ( "$ros2_control" != true || -n "$project" ) ]]; then
      echo "--bootstrap-project requires ROS control and excludes --project." >&2
      exit 64
    fi
    # Removed variables now belong in site settings.
    for removed in MANYFORGE_LOG_EVIDENCE_MIN_FREE_BYTES:disk_always_free_bytes MANYFORGE_DEV_MODEL_ROOTS:model_folders; do
      if [[ -v ${removed%%:*} ]]; then
        echo "${removed%%:*} is no longer read: set ${removed#*:} in the site settings file (MANYFORGE_DEV_SITE_SETTINGS) and unset the variable" >&2
        exit 64
      fi
    done
    # The development workbench and the manyforge product container (`run`)
    # never run at the same time, whatever their names: both serve on the
    # host network. Every workbench container carries the
    # manyforge.dev.ros2-control label; manyforge.product=true marks the product.
    running_workbenches=$(docker container ls --filter label=manyforge.dev.ros2-control \
      --filter status=running --filter status=paused --filter status=restarting \
      --format '{{.Names}} {{.Label "manyforge.product"}}') || {
      echo "Could not list running ManyForge containers." >&2
      exit 69
    }
    while read -r other other_product; do
      [[ -n "$other" ]] || continue
      [[ "$other_product" == true ]] || other_product=false
      [[ "$other_product" != "$product" ]] || continue
      if [[ "$product" == true ]]; then
        echo "A development workbench is running (container $other); stop it with scripts/compose-dev.sh stop before ./manyforge run." >&2
      else
        echo "ManyForge is running (container $other); stop it with ./manyforge stop before starting the development workbench." >&2
      fi
      exit 69
    done <<<"$running_workbenches"
    if docker inspect "$container_ref" >/dev/null 2>&1; then
      assert_owned_container || exit $?
      if [[ $(docker inspect -f '{{.State.Running}}' "$container_ref") == true ]]; then
        existing_ros=$(docker inspect -f '{{index .Config.Labels "manyforge.dev.ros2-control"}}' "$container_ref")
        if [[ "$existing_ros" == true && "$ros2_control" != true ]] ||
            [[ "$existing_ros" != true && "$ros2_control" == true ]]; then
          echo "A workbench with different runtime capabilities is already running; stop it before starting this ROS workbench." >&2
          exit 69
        fi
        if [[ -n "$bootstrap_project" ]]; then
          echo "A workbench is already running; use status, or stop it before selecting an empty ROS bootstrap." >&2
          exit 69
        fi
        if [[ "$operator_mode" == true || "$product" == true ]]; then
          operator_status true
          exit $?
        fi
        status_args=(status)
        if [[ -n "$project" ]]; then
          status_args+=(--project "$project")
        fi
        if frontend_ready && current=$(docker exec "$container_ref" python3 scripts/dev-workbench.py "${status_args[@]}" 2>/dev/null); then
          echo "$current"
          echo "Development workbench is already running at http://localhost:3000"
          exit 0
        fi
        echo "A different or unhealthy workbench is already running." >&2
        echo "Use '$0 stop' before selecting another scenario." >&2
        exit 69
      fi
      existing_mount=$(container_state_mount) || exit 69
      if [[ -z "$existing_mount" && -d "$runtime_root" && -n $(find "$runtime_root" -mindepth 1 -maxdepth 1 -print -quit) ]]; then
        echo "Refusing legacy unmounted transition into nonempty runtime root: $runtime_root; preserve/export legacy state and choose an empty root" >&2
        exit 69
      fi
      stop_with_evidence
    fi
    prepare_native_build || exit $?
    # Installation Composer settings and the Program runner's persistent
    # blackboard values survive stop/start (values are checked against the
    # applied Program; see DEVELOPMENT_WORKBENCH.md).
    state_base="$cache_base/state"
    if [[ "$operator_mode" == true ]]; then
      state_base="$cache_base/state/$operator_instance"
    fi
    composer_state="$state_base/composer"
    runner_state="$state_base/program-runner"
    mkdir -p "$composer_state" "$runner_state"
    serve_args=(serve)
    if [[ "$operator_mode" == true ]]; then
      runtime_root=${MANYFORGE_DEV_RUNTIME_STATE_ROOT:?explicit runtime state root required}
    fi
    [[ "$runtime_root" == /* ]] || { echo "Runtime state root must be an absolute host path" >&2; exit 64; }
    created_runtime_root=false
    if [[ "$operator_mode" != true && ! -d "$runtime_root" ]]; then
      mkdir -p "$runtime_root"
      created_runtime_root=true
    fi
    startup_mounts=()
    operator_labels=()
    if [[ "$operator_mode" == true ]]; then
      [[ "$ros2_control" == true && -z "$project" && -z "$bootstrap_project" ]] || { echo "G requires ROS and no auto-Load" >&2; exit 64; }
      install_root=${MANYFORGE_DEV_OPERATOR_INSTALL_ROOT:?qualified install root required}
      [[ "$runtime_root" == /* && "$runtime_root" != /tmp && "$runtime_root" != /tmp/* && "$runtime_root" != /run && "$runtime_root" != /run/* ]] || { echo "Operator runtime state requires persistent absolute host storage" >&2; exit 64; }
      mkdir -p "$runtime_root"
      [[ $(stat -f -c %T "$runtime_root") != tmpfs ]] || { echo "Operator runtime state cannot be tmpfs" >&2; exit 64; }
      [[ "$install_root" == /* && -d "$install_root" ]] || { echo "Qualified install root unavailable" >&2; exit 64; }
      serve_args+=(--operator-runtime --operator-install-root "$install_root"
        --operator-cell-id "${MANYFORGE_DEV_OPERATOR_CELL_ID:?original cell ID required}"
        --operator-instance-id "$operator_instance"
        --canonical-empty-admission-filename "${MANYFORGE_DEV_OPERATOR_ADMISSION:?qualified admission required}"
        --package-aggregate-sha256 "${MANYFORGE_DEV_OPERATOR_PACKAGE_SHA256:?qualified package digest required}"
        --composer-port 9000 --composer-bind-host 0.0.0.0)
      startup_mounts=(-v "$install_root:$install_root:ro")
      for option in COMPOSER_STATIC_DIR SITE_SETTINGS OPERATOR_NODE_CATALOG OPERATOR_ALARM_CATALOG; do
        variable="MANYFORGE_DEV_$option"
        if [[ -n ${!variable:-} ]]; then
          path=${!variable}
          [[ "$path" == /* ]] || { echo "Operator input must be absolute: $option" >&2; exit 64; }
          case "$option" in
            COMPOSER_STATIC_DIR) [[ -f "$path/index.html" ]] || exit 64; option_name=--composer-static-dir; parent=$path ;;
            SITE_SETTINGS) [[ -f "$path" ]] || exit 64; option_name=--site-settings; parent=$(dirname "$path") ;;
            OPERATOR_NODE_CATALOG) [[ -f "$path" ]] || exit 64; option_name=--node-catalog-path; parent=$(dirname "$path") ;;
            OPERATOR_ALARM_CATALOG) [[ -f "$path" ]] || exit 64; option_name=--alarm-catalog-path; parent=$(dirname "$path") ;;
          esac
          startup_mounts+=(-v "$parent:$parent:ro")
          serve_args+=("$option_name" "$path")
        fi
      done
      operator_labels=(--log-driver json-file --label "manyforge.launch-instance=$operator_instance"
        --label "manyforge.launch-input-digest=$operator_digest")
    fi
    if [[ "$product" == true ]]; then
      # As in operator mode: Composer serves the image's built GUI on 9000.
      serve_args+=(--composer-port 9000 --composer-bind-host 0.0.0.0
        --composer-static-dir /workspace/manyforge_composer/frontend/dist)
    fi
    # The standard workbench's machine site facts.
    if [[ "$operator_mode" != true && -n ${MANYFORGE_DEV_SITE_SETTINGS:-} ]]; then
      path=$MANYFORGE_DEV_SITE_SETTINGS
      [[ "$path" == /* ]] || { echo "Development site settings must be an absolute path" >&2; exit 64; }
      [[ -f "$path" ]] || { echo "Development site settings file is unavailable: $path" >&2; exit 64; }
      parent=$(dirname "$path")
      [[ " ${startup_mounts[*]} " == *" $parent:$parent:ro "* ]] || startup_mounts+=(-v "$parent:$parent:ro")
      serve_args+=(--site-settings "$path")
    fi
    writable_state=("$runtime_root" "$composer_state" "$runner_state")
    [[ "$product" == true ]] || writable_state+=("$cache_root/node_modules")
    for directory in "${writable_state[@]}"; do
      if [[ ! -w "$directory" ]]; then
        echo "ROS workbench requires a writable host-owned directory: $directory" >&2
        exit 69
      fi
    done
    if [[ -n "$project" ]]; then
      serve_args+=(--project "$project")
    fi
    if [[ -n "$bootstrap_project" ]]; then
      serve_args+=(--bootstrap-project "$bootstrap_project")
    fi
    # The readiness deadline below starts only after this build step.
    [[ "$product" == true ]] || run_native_build || exit $?
    # Same inode lock as the child launcher: hold it across overlap check,
    # rotation, durable session switch and creation of the new container.
    exec {session_lock_fd}<"$runtime_root"
    flock --exclusive --nonblock "$session_lock_fd" || { echo "Another workbench owns the state-root lock" >&2; exit 69; }
    locked_identity=$(stat -L -c '%d:%i' "/proc/self/fd/$session_lock_fd")
    session_id=$(tr -d '-' </proc/sys/kernel/random/uuid)

    # One throwaway helper container for the entire start phase (OD-542):
    # validates site settings/project folders, verifies no overlapping live
    # bind mount, rotates quiescent logs/evidence, and prepares the session.
    prep_mounts=(-i -v "$runtime_root:$runtime_root")
    prep_args=(start-prep --runtime-root "$runtime_root" --session-id "$session_id"
      --locked-identity "$locked_identity" --rotate)
    if is_default_runtime_root "$runtime_root"; then
      default_roots=$(realpath -m "$cache_base/runtime")
      prep_mounts+=(-v "$default_roots:$default_roots")
      prep_args+=(--default-roots "$default_roots")
    fi
    if [[ -n "$stopped_container_receipt" ]]; then
      prep_args+=(--stopped-container-receipt "$stopped_container_receipt")
    fi
    if [[ -n ${MANYFORGE_DEV_SITE_SETTINGS:-} ]]; then
      site_dir=$(dirname "$MANYFORGE_DEV_SITE_SETTINGS")
      prep_mounts+=(-v "$site_dir:$site_dir:ro")
      prep_args+=(--site-settings "$MANYFORGE_DEV_SITE_SETTINGS")
    fi
    prep_records=()
    prep_fd=
    exec {prep_fd}< <(emit_start_prep_stdin "$runtime_root" | run_helper_container "${prep_mounts[@]}" -- "${prep_args[@]}")
    prep_pid=$!
    mapfile -d '' -t prep_records <&"$prep_fd"
    exec {prep_fd}<&-
    prep_rc=0
    wait "$prep_pid" || prep_rc=$?
    if ((prep_rc != 0)); then
      if [[ "$created_runtime_root" == true ]]; then
        rmdir "$runtime_root" 2>/dev/null || true
      fi
      if ((prep_rc == 64)); then
        exit 64
      fi
      exit 69
    fi

    project_mappings=${prep_records[0]:-}
    project_roots=()
    model_roots=()
    for ((i = 1; i + 1 < ${#prep_records[@]}; i += 2)); do
      folder=${prep_records[i]}
      project_root=${prep_records[i + 1]}
      if [[ -z "$project_root" ]]; then
        if [[ ! -d "$folder" ]]; then
          echo "model_folder_invalid: model folder must be an existing absolute directory: '$folder'" >&2
          exit 64
        fi
        model_roots+=("$folder")
        continue
      fi
      if [[ ! -d "$folder" ]]; then
        echo "project_folder_invalid: project folder must be an existing absolute directory: '$folder'" >&2
        exit 64
      fi
      startup_mounts+=(-v "$folder:$project_root")
      project_roots+=("$project_root")
    done
    project_environment=()
    if ((${#project_roots[@]})); then
      project_environment=(-e "MANYFORGE_DEV_PROJECT_ROOTS=$(IFS=,; printf '%s' "${project_roots[*]}")")
      project_environment+=(-e "MANYFORGE_PROJECT_ROOT_MAPPINGS=$project_mappings")
    fi

    session_environment=(-e "MANYFORGE_DEV_COLD_SESSION_ID=$session_id")
    if [[ -v MANYFORGE_DEV_ISAAC_HOST ]]; then
      session_environment+=(--env MANYFORGE_DEV_ISAAC_HOST)
    fi
    for variable in MANYFORGE_EXPERIMENTAL_MIDTICK_STAMP MANYFORGE_EXPERIMENTAL_V0_PAYLOAD \
        MANYFORGE_EXPERIMENTAL_SCHEDULED_SPRING_BACK_FAST \
        MANYFORGE_EXPERIMENTAL_RELEASE_TIMER_LATENCY_MS \
        MANYFORGE_EXPERIMENTAL_REPLACEMENT_START_ALLOWANCE_MS; do
      [[ ! -v "$variable" ]] || session_environment+=(--env "$variable")
    done
    # AI model tokens: an ai_model component names its token variable
    # MANYFORGE_AI_*; forward each by name only (the value never enters argv).
    while IFS= read -r variable; do
      [[ $variable != MANYFORGE_AI_* ]] || session_environment+=(--env "$variable")
    done < <(compgen -e)
    rt_args=(--ulimit "rtprio=${rtprio_limit}:${rtprio_limit}")
    start_seconds=$SECONDS
    [[ "$product" != true ]] || echo "ManyForge $(<"$repo_root/VERSION"): starting ($image)"
    # PYTHONPYCACHEPREFIX for `docker exec` too, which skips the entrypoint
    # that sets it: the status reads use the image's bytecode.
    # Start after overlap validation so the sidecar's source bind does not
    # appear to be a pre-existing runtime-root user.
    if ! ensure_handeye_image; then
      echo "Hand-eye calibration image is unavailable. The workbench will start without calibration." >&2
    fi
    start_container_starter || exit $?
    container_ref=$(docker run -d \
      --name "$container_name" \
      --label "manyforge.dev.ros2-control=$ros2_control" \
      --label "manyforge.product=$product" \
      --label "manyforge.workbench-session=$session_id" \
      "${operator_labels[@]}" \
      "${native_container[@]}" \
      "${starter_workbench_args[@]}" \
      "${startup_mounts[@]}" \
      --ulimit memlock=-1:-1 \
      "${rt_args[@]}" \
      --log-opt max-size=50m \
      --log-opt max-file=3 \
      -e MANYFORGE_STATE_DIR=/var/lib/manyforge \
      -e PYTHONPYCACHEPREFIX=/tmp/manyforge-pycache \
      "${session_environment[@]}" \
      "${project_environment[@]}" \
      -v "$runtime_root:/tmp/manyforge-state" \
      -v "$composer_state:/var/lib/manyforge/composer" \
      -v "$runner_state:/var/lib/manyforge/program-runner" \
      "$image_id" \
      python3 scripts/dev-workbench.py "${serve_args[@]}")
    started_container=true
    [[ "$product" != true ]] || echo "  container started"
    # Bind container ID inside the already-running container (0 throwaway containers).
    docker exec "$container_ref" python3 -m scripts.lib.launcher_helper bind-container \
      /tmp/manyforge-state --session-id "$session_id" --locked-identity "$locked_identity" \
      --container-id "$container_ref"
    # The running container is now the process-set boundary. Its launcher
    # takes the root flock before opening any store; contenders recheck all
    # live overlapping mounts while holding the lock before any rotation.
    exec {session_lock_fd}<&-
    deadline=$((SECONDS + ${MANYFORGE_DEV_START_TIMEOUT_SECONDS:-900}))
    # OD-470 (z) W4: wait for serve's ready line in the container's output
    # (no polling), printing the start-up phases serve writes there as they
    # come (OD-485 (a)); then one status read gives the output (the development
    # workbench also needs frontend_ready first, as 0.4.1, decision 123a).
    ready=0
    wait_for_ready_line "$deadline" || ready=$?
    if ((ready == 0)); then
      print_peer_kits >&2
      if [[ "$operator_mode" == true || "$product" == true ]]; then
        if current=$(operator_status true 2>/dev/null); then
          if [[ "$product" == true ]]; then
            echo "ManyForge is ready in $((SECONDS - start_seconds)) s: http://localhost:9000"
            echo "  From another machine: http://<this machine's address>:9000"
            echo "  More: ./manyforge status | logs | stop"
          else
            echo "$current"
          fi
          started_container=false
          exit 0
        fi
      else
        status_args=(status)
        if [[ -n "$project" ]]; then
          status_args+=(--project "$project")
        fi
        if frontend_ready && current=$(docker exec "$container_ref" python3 scripts/dev-workbench.py "${status_args[@]}" 2>/dev/null); then
          echo "$current"
          echo "Development workbench: http://localhost:3000"
          started_container=false
          exit 0
        fi
      fi
    fi
    docker logs --timestamps --tail 200 "$container_ref" >&2
    # Timed out (1); else the output ended: the container stopped (2).
    if ((ready == 1)); then
      echo "Development workbench did not become ready before its bounded startup timeout." >&2
    fi
    exit 69
    ;;
  status)
    if [[ "$operator_mode" == true ]]; then
      (($# == 0)) || { usage; exit 64; }
      if docker inspect "$container_ref" >/dev/null 2>&1; then
        operator_status
      else
        # A daemon/transport error is not proof of absence.
        candidates=$(docker container ls --all --no-trunc --format '{{.ID}} {{.Names}}')
        present=false
        while read -r cid cname; do
          if [[ "$cid" == "$container_ref" || "$cname" == "$container_ref" ]]; then
            present=true
            break
          fi
        done <<<"$candidates"
        [[ "$present" == false ]] || { echo "Container inspection failed despite listed occurrence" >&2; exit 75; }
        echo '{"container_id":null,"running":false,"workbench":null}'
      fi
      exit $?
    fi
    (($# == 0)) || { usage; exit 64; }
    docker inspect "$container_ref" >/dev/null 2>&1 || {
      echo "$display_name is stopped." >&2
      exit 69
    }
    [[ $(docker inspect -f '{{.State.Running}}' "$container_ref") == true ]] || {
      echo "$display_name container is not running." >&2
      exit 69
    }
    if [[ $(docker inspect -f '{{index .Config.Labels "manyforge.product"}}' "$container_ref") == true ]]; then
      operator_status true
      exit $?
    fi
    docker exec "$container_ref" python3 scripts/dev-workbench.py status
    ;;
  stop)
    keep_evidence=false
    if [[ ${1:-} == --keep-evidence ]]; then
      keep_evidence=true
      shift
    fi
    (($# == 0)) || { usage; exit 64; }
    if docker inspect "$container_ref" >/dev/null 2>&1; then
      use_container_image
      stop_with_evidence
    elif [[ "$keep_evidence" == true || "$operator_mode" == true ]]; then
      echo "Cannot preserve evidence: the $display_name container does not exist." >&2
      exit 69
    else
      stop_container_starter
    fi
    if [[ "$display_name" == "Development workbench" ]]; then
      echo "Development workbench is stopped. Build and npm caches were retained."
    else
      echo "$display_name is stopped."
    fi
    ;;
  logs)
    docker logs "$@" "$container_ref"
    ;;
  collect)
    # One bounded bug-report bundle of one run (--list: one line per run),
    # read from the state root on the host; runs inside one read-only helper
    # container with scratch TMPDIR inside the mounted output folder (OD-542).
    collect_mounts=(-v "$runtime_root:$runtime_root:ro")
    collect_list=false
    collect_out=
    collect_args=()
    while (($#)); do
      case "$1" in
        --list)
          collect_list=true
          collect_args+=("$1")
          shift
          ;;
        --out)
          if (($# >= 2)); then
            collect_out=$(realpath -m "$2")
            collect_args+=(--out "$collect_out")
            shift 2
          else
            collect_args+=("$1")
            shift
          fi
          ;;
        --out=*)
          collect_out=$(realpath -m "${1#--out=}")
          collect_args+=(--out "$collect_out")
          shift
          ;;
        *)
          collect_args+=("$1")
          shift
          ;;
      esac
    done
    if [[ "$collect_list" != true ]]; then
      if [[ -n "$collect_out" ]]; then
        out_dir=$(dirname "$collect_out")
      else
        out_dir=$(pwd)
      fi
      mkdir -p "$out_dir"
      collect_mounts+=(-v "$out_dir:$out_dir" -e "TMPDIR=$out_dir")
      [[ -n "$collect_out" ]] || collect_mounts+=(-w "$out_dir")
    fi
    use_container_image
    run_helper_container "${collect_mounts[@]}" -- collect "$runtime_root" "${collect_args[@]}"
    ;;
  *) usage; exit 64 ;;
esac
