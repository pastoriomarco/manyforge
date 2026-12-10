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
retention_helper="$repo_root/scripts/lib/export_retention.py"
session_helper="$repo_root/scripts/lib/workbench_session.py"
project=
bootstrap_project=
ros2_control=true
started_container=false
stopped_container_receipt=
operator_instance=${MANYFORGE_DEV_LAUNCH_INSTANCE_ID:-}
operator_digest=${MANYFORGE_DEV_LAUNCH_INPUT_DIGEST:-}
operator_mode=false
# true for `run`: the prebuilt manyforge image, not the source checkout.
product=false
# What status and stop messages call this installation (./manyforge sets it).
display_name=${MANYFORGE_DEV_DISPLAY_NAME:-Development workbench}
container_ref=${MANYFORGE_DEV_EXPECTED_CONTAINER_ID:-$container_name}
# The image ID, read once (prepare_native_build, or `run` when present).
image_id=

# Read the host project folders from the same site file used by the Manager.
read_project_folders() {
  project_folders=()
  [[ -n ${MANYFORGE_DEV_SITE_SETTINGS:-} ]] || return 0
  local reader_fd reader_pid
  exec {reader_fd}< <(python3 - "$MANYFORGE_DEV_SITE_SETTINGS" "$repo_root" <<'PY'
import importlib.util, json, os, sys

try:
    if not os.path.isabs(sys.argv[1]):
        raise ValueError("site settings path must be absolute")
    with open(sys.argv[1], encoding="utf-8") as stream:
        site = json.load(stream)
    # The schema line, the members and the disk limits: the launchers' one
    # Python reader (manyforge_operator/run_session.py), loaded by file.
    spec = importlib.util.spec_from_file_location(
        "manyforge_run_session", os.path.join(sys.argv[2], "manyforge_operator/run_session.py"))
    run_session = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = run_session
    spec.loader.exec_module(run_session)
    run_session.site_disk_limits(site)
    folders = site.get("project_folders", [])
    if not isinstance(folders, list):
        raise ValueError("project_folders must be a list of absolute host paths")
    seen = set()
    for folder in folders:
        if not isinstance(folder, str) or not os.path.isabs(folder) or not os.path.isdir(folder):
            raise ValueError(f"project folder must be an existing absolute directory: {folder!r}")
        if folder in seen:
            raise ValueError(f"project_folders repeats {folder!r}")
        seen.add(folder)
        name = os.path.basename(os.path.normpath(folder)) or "/"
        if ":" in folder or "," in name or name != name.strip():
            raise ValueError(f"unsupported project folder {folder!r}: paths cannot contain ':', and folder names cannot contain ',' or start or end with whitespace; rename the folder")
        sys.stdout.buffer.write(os.fsencode(folder) + b"\0")
except json.JSONDecodeError as error:
    print(f"project_folder_invalid: site settings file must be JSON: {error}", file=sys.stderr)
    raise SystemExit(64)
except (OSError, ValueError, TypeError, AttributeError) as error:
    print(f"project_folder_invalid: {error}", file=sys.stderr)
    raise SystemExit(64)
PY
  )
  reader_pid=$!
  mapfile -d '' -t project_folders <&"$reader_fd"
  exec {reader_fd}<&-
  wait "$reader_pid" || return 64
}

project_root_taken() {
  local root
  for root in "${project_roots[@]}"; do
    [[ "$root" != "$1" ]] || return 0
  done
  return 1
}

if [[ -n "$operator_instance" ]]; then
  operator_mode=true
  [[ "$operator_instance" != . && "$operator_instance" != .. && "$operator_instance" != */* && "$operator_instance" != *\\* ]] || { echo "Invalid operator instance path" >&2; exit 64; }
  [[ "$operator_digest" =~ ^[0-9a-f]{64}$ ]] || { echo "Invalid operator input digest" >&2; exit 64; }
  [[ "$image" =~ ^sha256:[0-9a-f]{64}$ ]] || { echo "Operator requires an explicit full image ID" >&2; exit 64; }
fi

# One container inspection (on stdin): in operator mode, refuses a foreign or
# changed container; then prints its State.Running (true or false).
owned_running_state() {
  python3 -c '
import json,sys
row=json.load(sys.stdin); labels=row["Config"].get("Labels") or {}
operator, expected_id, image, instance, digest=sys.argv[1:]
if operator == "true" and ((expected_id and row["Id"] != expected_id) or row["Image"] != image or labels.get("manyforge.launch-instance") != instance or labels.get("manyforge.launch-input-digest") != digest):
    raise SystemExit("Refusing foreign or changed operator container")
print("true" if row["State"]["Running"] else "false")
' "$operator_mode" "${MANYFORGE_DEV_EXPECTED_CONTAINER_ID:-}" "$image" "$operator_instance" "$operator_digest"
}

assert_owned_container() {
  [[ "$operator_mode" == true ]] || return 0
  docker inspect --format '{{json .}}' "$container_ref" | owned_running_state >/dev/null
}

assert_runtime_root_available() {
  local running
  running=$(docker container ls --filter status=running --filter status=paused --filter status=restarting \
    --quiet --no-trunc) || return $?
  [[ -n "$running" ]] || return 0
  local -a running_ids
  mapfile -t running_ids <<<"$running"
  docker inspect "${running_ids[@]}" | python3 -c '
import json,os,sys
root=os.path.realpath(sys.argv[1])
try:
    rows=json.load(sys.stdin)
    if not isinstance(rows,list):
        raise ValueError("container inspection is not a list")
except (ValueError,TypeError) as error:
    raise SystemExit("Could not verify exclusive ManyForge state root: "+str(error))
for row in rows:
    if not any(row["State"].get(key, False) for key in ("Running", "Paused", "Restarting")):
        continue
    for mount in row["Mounts"]:
        if mount.get("Type") == "bind":
            source=os.path.realpath(mount["Source"])
            if os.path.commonpath((source,root)) in (source,root):
                raise SystemExit("Refusing overlapping live ManyForge state root: "+root+" already bound by "+row["Id"])
' "$runtime_root"
}

operator_status() {
  local require_ready=${1:-false}
  local inspect running current code
  # One inspection: the ownership check, the running state and the output.
  inspect=$(docker inspect --format '{{json .}}' "$container_ref") || return $?
  running=$(owned_running_state <<<"$inspect") || return $?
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
  fi
  python3 -c '
import json,sys
row=json.loads(sys.argv[1]);workbench=json.loads(sys.argv[2])
print(json.dumps({"container_id":row["Id"],"image_id":row["Image"],"labels":row["Config"].get("Labels") or {},"running":row["State"]["Running"],"workbench":workbench,"log_reference":"docker logs "+row["Id"]},sort_keys=True,separators=(",",":")))
' "$inspect" "$current" || return $?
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
      # The prebuilt image prints each start-up phase as serve reaches it.
      '{"startup_phase":'*)
        [[ "$product" != true ]] || echo "  $(python3 "$repo_root/scripts/lib/startup_progress.py" <<<"$line")" ;;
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
  # Fast DDS talks over UDP loopback, not shared memory: a process killed
  # after a hang leaves its SHM port behind; long-lived participants (the
  # execution host) keep writing into the unlinked old port, so a
  # replacement that reuses its participant id never receives their
  # requests (Fast DDS 3.6.2). An explicit value is kept. rmw_fastrtps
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

  if ! capture_stopped_container; then
    enforce_retained_limit || true
    return 69
  fi
}

# The container's runtime state mount, resolved; empty without one.
container_state_mount() {
  docker inspect --format '{{json .Mounts}}' "$container_ref" | python3 -c '
import json,pathlib,sys
mounts=json.load(sys.stdin)
roots=[row["Source"] for row in mounts if row.get("Type")=="bind" and row.get("Destination")=="/tmp/manyforge-state"]
if len(roots)>1: raise SystemExit("Ambiguous runtime state mount")
print(pathlib.Path(roots[0]).resolve() if roots else "")
'
}

rotate_quiescent_root() {
  local runtime_root=$1
  local -a aggregate=()
  if [[ -z ${MANYFORGE_DEV_RUNTIME_STATE_ROOT:-} ]] && python3 -c '
import pathlib,sys
raise SystemExit(0 if pathlib.Path(sys.argv[1]).resolve().parent == pathlib.Path(sys.argv[2]).resolve() else 1)
' "$runtime_root" "$cache_base/runtime"; then
    aggregate=(--default-roots "$cache_base/runtime")
  fi
  if assert_runtime_root_available; then
    local -a site=()
    [[ -z ${MANYFORGE_DEV_SITE_SETTINGS:-} ]] || site=(--site-settings "$MANYFORGE_DEV_SITE_SETTINGS")
    python3 "$retention_helper" rotate "$runtime_root" "${aggregate[@]}" "${site[@]}" || echo "WARNING ManyForge retention helper failed; runtime remains available" >&2
  else
    echo "WARNING ManyForge retention skipped: state root has another live user or inspection failed" >&2
  fi
}

capture_stopped_container() {
  local mounted_root timestamp evidence_root evidence_path partial_path inspect_format kind
  local inspect_summary tail_path
  local -a prepare_options=()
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
  prepare_options=(--state-root "$mounted_root")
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
  if ! inspect_summary=$(docker inspect --format "$inspect_format" "$container_ref" | python3 -c '
import json,sys
data=sys.stdin.buffer.read(65537)
if len(data)>65536: raise SystemExit("Stopped-container summary exceeds 64KB")
row=json.loads(data)
if row["state"]["running"] is not False or row["state"]["status"] not in ("exited","dead","created"):
    raise SystemExit("Container is no longer stopped")
print(json.dumps(row,separators=(",",":")))
'); then
    echo "Could not inspect the stopped-container capture." >&2
    echo "Container is stopped, capture failed, container retained: $container_ref; manually export or explicitly remove after investigation" >&2
    return 69
  fi
  if ! partial_path=$(python3 "$retention_helper" prepare "$evidence_root" --timestamp "$timestamp" "${prepare_options[@]}" <<<"$inspect_summary"); then
    echo "Could not prepare the stopped-container capture. Partial evidence: $evidence_root" >&2
    echo "Container is stopped, capture failed, container retained: $container_ref; manually export or explicitly remove after investigation" >&2
    return 69
  fi
  tail_path="$partial_path/.docker.log.next"
  # Docker's receive time on every line, to match the tail to History times.
  if ! docker logs --timestamps "$container_ref" 2>&1 | python3 "$retention_helper" tail "$tail_path"; then
    echo "Could not copy container logs. Partial evidence: $partial_path" >&2
    echo "Container is stopped, capture failed, container retained: $container_ref; manually export or explicitly remove after investigation" >&2
    return 69
  fi
  if ! mv --no-target-directory "$tail_path" "$partial_path/docker.log"; then
    echo "Could not replace bounded console tail. Partial evidence: $partial_path" >&2
    echo "Container is stopped, capture failed, container retained: $container_ref; prior tail preserved" >&2
    return 69
  fi
  if ! mv --no-clobber --no-target-directory "$partial_path" "$evidence_path" || [[ -e "$partial_path" ]]; then
    echo "Could not finalize evidence folder. Partial evidence: $partial_path" >&2
    echo "Container is stopped, capture failed, container retained: $container_ref" >&2
    return 69
  fi
  [[ $(docker inspect -f '{{.State.Running}}' "$container_ref") == false ]] || return 69
  if ! docker rm "$container_ref" >/dev/null; then
    echo "Evidence was preserved at $evidence_path, but the stopped container could not be removed." >&2
    return 69
  fi
  echo "Evidence preserved at $evidence_path"
  [[ -z "$mounted_root" ]] || stopped_container_receipt="$evidence_path/docker-inspect.json"
  [[ -z "$mounted_root" ]] || rotate_quiescent_root "$mounted_root"
}

enforce_retained_limit() {
  local current=$container_ref current_id ids candidates older mode
  current_id=$(docker inspect --format '{{.Id}}' "$current") || return 69
  ids=$(docker container ls --all --filter label=manyforge.dev.ros2-control --quiet --no-trunc) || return 69
  [[ -n "$ids" ]] || return 0
  local -a stopped_ids
  mapfile -t stopped_ids <<<"$ids"
  candidates=$(docker inspect "${stopped_ids[@]}" | python3 "$retention_helper" retained "$repo_root" \
    --current-id "$current_id" --legacy-evidence "${MANYFORGE_DEV_EVIDENCE_ROOT:-$cache_base/evidence}") || return 69
  while read -r older mode; do
    [[ -n "$older" ]] || continue
    # Requalify the actual stopped occurrence immediately before retrying it.
    [[ $(docker inspect "$older" | python3 "$retention_helper" retained "$repo_root" \
      --current-id "$current_id" --legacy-evidence "${MANYFORGE_DEV_EVIDENCE_ROOT:-$cache_base/evidence}") == "$older $mode" ]] || continue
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
    # Removed variables: the disk limits are site settings members now.
    for removed in MANYFORGE_LOG_EVIDENCE_MAX_DISK_PERCENT:disk_max_percent \
        MANYFORGE_LOG_EVIDENCE_MIN_FREE_BYTES:disk_always_free_bytes; do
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
      assert_owned_container || return $?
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
    # The selected container is already absent here. A different live owned
    # container must never share these journals, even with an explicit override.
    assert_runtime_root_available || exit 69
    if [[ "$operator_mode" != true ]]; then
      mkdir -p "$runtime_root"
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
    # Generic machine site facts (manyforge.site.v2), independent of Isaac.
    if [[ "$operator_mode" != true && -n ${MANYFORGE_DEV_SITE_SETTINGS:-} ]]; then
      path=$MANYFORGE_DEV_SITE_SETTINGS
      [[ "$path" == /* ]] || { echo "Development site settings must be an absolute path" >&2; exit 64; }
      [[ -f "$path" ]] || { echo "Development site settings file is unavailable: $path" >&2; exit 64; }
      parent=$(dirname "$path")
      [[ " ${startup_mounts[*]} " == *" $parent:$parent:ro "* ]] || startup_mounts+=(-v "$parent:$parent:ro")
      serve_args+=(--site-settings "$path")
    fi
    # Project folders are user-selected host directories. Reordering folders
    # with equal basenames may change their destination suffixes.
    read_project_folders
    project_roots=()
    project_mapping_arguments=()
    for folder in "${project_folders[@]}"; do
      project_name=$(basename -- "$(realpath -s -- "$folder")")
      project_root="/projects/$project_name"
      project_suffix=2
      while project_root_taken "$project_root"; do
        project_root="/projects/$project_name-$project_suffix"
        ((project_suffix+=1))
      done
      startup_mounts+=(-v "$folder:$project_root")
      project_roots+=("$project_root")
      project_mapping_arguments+=("$folder" "$project_root")
    done
    project_environment=()
    if ((${#project_roots[@]})); then
      project_environment=(-e "MANYFORGE_DEV_PROJECT_ROOTS=$(IFS=,; printf '%s' "${project_roots[*]}")")
      project_mappings=$(python3 -c 'import json,sys; print(json.dumps([{"hostPath": a, "containerPath": b} for a,b in zip(sys.argv[1::2],sys.argv[2::2])], separators=(",", ":")))' "${project_mapping_arguments[@]}")
      project_environment+=(-e "MANYFORGE_PROJECT_ROOT_MAPPINGS=$project_mappings")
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
    rotate_quiescent_root "$runtime_root"
    # Same inode lock as the child launcher: hold it across the final old-
    # process proof, durable session switch and creation of the new container.
    exec {session_lock_fd}<"$runtime_root"
    flock --exclusive --nonblock "$session_lock_fd" || { echo "Another workbench owns the state-root lock" >&2; exit 69; }
    assert_runtime_root_available || exit 69
    session_id=$(python3 -c 'import uuid;print(uuid.uuid4().hex)')
    session_proof=()
    [[ -z "$stopped_container_receipt" ]] || session_proof=(--stopped-container-receipt "$stopped_container_receipt")
    [[ -z ${MANYFORGE_DEV_SITE_SETTINGS:-} ]] || session_proof+=(--site-settings "$MANYFORGE_DEV_SITE_SETTINGS")
    python3 "$session_helper" "$runtime_root" --session-id "$session_id" --lock-fd "$session_lock_fd" "${session_proof[@]}" >/dev/null
    session_environment=(-e "MANYFORGE_DEV_COLD_SESSION_ID=$session_id")
    # Motion-trace snapshots for the debug export are kept by default in the
    # capped store (64 MiB, oldest first); set it empty to keep traces inline.
    export MANYFORGE_MOTION_TRACE_DIR="${MANYFORGE_MOTION_TRACE_DIR-/tmp/manyforge-state/motion-traces}"
    for variable in MANYFORGE_MOTION_TRACE_DIR \
        MANYFORGE_EXPERIMENTAL_RELEASE_TIMER \
        MANYFORGE_EXPERIMENTAL_MIDTICK_STAMP MANYFORGE_EXPERIMENTAL_V0_PAYLOAD \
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
    start_seconds=$SECONDS
    [[ "$product" != true ]] || echo "ManyForge $(<"$repo_root/VERSION"): starting ($image)"
    # PYTHONPYCACHEPREFIX for `docker exec` too, which skips the entrypoint
    # that sets it: the status reads use the image's bytecode.
    container_ref=$(docker run -d \
      --name "$container_name" \
      --label "manyforge.dev.ros2-control=$ros2_control" \
      --label "manyforge.product=$product" \
      --label "manyforge.workbench-session=$session_id" \
      "${operator_labels[@]}" \
      "${native_container[@]}" \
      "${startup_mounts[@]}" \
      --ulimit memlock=-1:-1 \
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
    python3 "$session_helper" "$runtime_root" --session-id "$session_id" --lock-fd "$session_lock_fd" --bind-container-id "$container_ref"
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
        present=$(python3 -c '
import sys
ref=sys.argv[1]
print(any(ref in line.split() for line in sys.stdin), end="")
' "$container_ref" <<<"$candidates")
        [[ "$present" == False ]] || { echo "Container inspection failed despite listed occurrence" >&2; exit 75; }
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
      stop_with_evidence
    elif [[ "$keep_evidence" == true || "$operator_mode" == true ]]; then
      echo "Cannot preserve evidence: the $display_name container does not exist." >&2
      exit 69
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
    # read from the state root on the host; the application need not run and
    # nothing in it changes.
    python3 "$repo_root/scripts/lib/collect_bundle.py" "$runtime_root" "$@"
    ;;
  *) usage; exit 64 ;;
esac
