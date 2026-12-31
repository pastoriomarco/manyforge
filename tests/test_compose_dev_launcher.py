from __future__ import annotations

import json
import os
import tempfile
import re
import subprocess
from pathlib import Path

import pytest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
LAUNCHER = REPOSITORY_ROOT / "scripts" / "compose-dev.sh"


def _copy_retention_helper(launcher: Path) -> None:
    (launcher.parents[1] / "VERSION").write_text((REPOSITORY_ROOT / "VERSION").read_text())
    target = launcher.parent / "lib/export_retention.py"
    target.parent.mkdir(exist_ok=True)
    for name in (
        "export_retention.py",
        "workbench_session.py",
        "startup_progress.py",
        "collect_bundle.py",
        "launcher_helper.py",
        "ros_discovery.py",
    ):
        (target.parent / name).write_text(
            (REPOSITORY_ROOT / "scripts/lib" / name).read_text()
        )
    # The session helper loads the shared run selection by file.
    shared = launcher.parents[1] / "manyforge_operator/run_session.py"
    shared.parent.mkdir(exist_ok=True)
    shared.write_text((REPOSITORY_ROOT / "manyforge_operator/run_session.py").read_text())
    # The History reader is imported from its package, with the modules it uses.
    package = launcher.parents[1] / "manyforge_headless_api"
    package.mkdir(exist_ok=True)
    for name in ("__init__.py", "history_export.py", "error_render.py", "error_codes.py"):
        (package / name).write_text((REPOSITORY_ROOT / "manyforge_headless_api" / name).read_text())


def _copy_writable_launcher(tmp_path: Path) -> Path:
    launcher = tmp_path / "workspace/scripts" / LAUNCHER.name
    launcher.parent.mkdir(parents=True)
    launcher.write_text(LAUNCHER.read_text(encoding="utf-8"), encoding="utf-8")
    _copy_retention_helper(launcher)
    return launcher


def _fake_docker_environment(tmp_path: Path, **settings: str) -> dict[str, str]:
    fake_bin = tmp_path / "bin"
    fake_bin.mkdir()
    docker = fake_bin / "docker"
    docker.write_text(
        """#!/usr/bin/env bash
set -euo pipefail
printf '%s\\n' "$*" >> "$FAKE_DOCKER_CALLS"
command=${1:-}
shift || true
reference=${@: -1}
if [[ -n ${FAKE_OLDER_ID:-} && "$reference" == "$FAKE_OLDER_ID" ]]; then
  export FAKE_ACTUAL_ID=$FAKE_OLDER_ID
  export FAKE_ACTUAL_STATE_ROOT=${FAKE_OLDER_STATE_ROOT:-}
  export FAKE_LOGS_FAIL=${FAKE_OLDER_LOGS_FAIL:-false}
fi
case "$command" in
  inspect)
    [[ ${FAKE_INSPECT_FAIL:-false} != true ]] || exit 1
    if [[ "$reference" == *-container-starter ]]; then
      [[ -e "$FAKE_DOCKER_STARTED.starter" ]] || exit 1
      printf 'starter-instance %s\\n' "${reference%-container-starter}"
      exit 0
    fi
    [[ ${FAKE_CONTAINER_PRESENT:-true} == true || -e ${FAKE_DOCKER_STARTED:-/nonexistent} || ${1:-} == other-owned-container ]] || exit 1
    if [[ ${1:-} == --format && ${2:-} == '{{json .}}' ]]; then
      python3 -c 'import json,os;print(json.dumps({"Id":os.environ.get("FAKE_ACTUAL_ID","d"*64),"Image":os.environ["MANYFORGE_DEV_IMAGE"],"Config":{"Labels":{"manyforge.launch-instance":os.environ.get("FAKE_ACTUAL_INSTANCE",os.environ.get("MANYFORGE_DEV_LAUNCH_INSTANCE_ID","")),"manyforge.launch-input-digest":os.environ.get("MANYFORGE_DEV_LAUNCH_INPUT_DIGEST","")}},"State":{"Running":os.environ.get("FAKE_EXIT_AFTER_RUN")!="true" and os.environ.get("FAKE_INITIAL_EXITED")!="true" and not os.path.exists(os.environ["FAKE_DOCKER_STOPPED"])}}))'
    elif [[ ${1:-} == --format && ${2:-} == '{{json .}}'*launch-instance* ]]; then
      # One inspection: the JSON line, then running|id|image|digest|instance.
      python3 -c 'import json,os;r=os.environ.get("FAKE_EXIT_AFTER_RUN")!="true" and os.environ.get("FAKE_INITIAL_EXITED")!="true" and not os.path.exists(os.environ["FAKE_DOCKER_STOPPED"]);i=os.environ.get("FAKE_ACTUAL_ID","d"*64);n=os.environ.get("FAKE_ACTUAL_INSTANCE",os.environ.get("MANYFORGE_DEV_LAUNCH_INSTANCE_ID",""));g=os.environ.get("MANYFORGE_DEV_LAUNCH_INPUT_DIGEST","");im=os.environ["MANYFORGE_DEV_IMAGE"];print(json.dumps({"Id":i,"Image":im,"Config":{"Labels":{"manyforge.launch-instance":n,"manyforge.launch-input-digest":g}},"State":{"Running":r}}));print("|".join(["true" if r else "false",i,im,g,n]))'
    elif [[ ${1:-} == -f && ${2:-} == '{{.Image}}' ]]; then
      printf '%s\\n' "${FAKE_CONTAINER_IMAGE:-$MANYFORGE_DEV_IMAGE}"
    elif [[ ${1:-} == -f && ${2:-} == *manyforge.product* ]]; then
      printf '%s\\n' "${FAKE_PRODUCT_LABEL:-false}"
    elif [[ ${1:-} == -f && ${2:-} == *Config.Labels* ]]; then
      printf '%s\\n' "${FAKE_ROS_LABEL:-true}"
    elif [[ ${1:-} == -f ]]; then
      if [[ ( -e "$FAKE_DOCKER_STOPPED" && ${FAKE_STILL_RUNNING:-false} != true ) || ${FAKE_INITIAL_EXITED:-false} == true || ${FAKE_EXIT_AFTER_RUN:-false} == true ]]; then
        printf 'false\\n'
      else
        printf 'true\\n'
      fi
    elif [[ ${1:-} == --format && ${2:-} == '{{.Id}}' ]]; then
      printf '%s\\n' "${FAKE_ACTUAL_ID:-dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd}"
    elif [[ ${1:-} == --format && ${2:-} == *'range .Mounts'* && "$reference" == other-owned-container ]]; then
      printf '%s\\n' "$FAKE_BOUND_STATE_ROOT"
    elif [[ ${1:-} == --format && ${2:-} == *'range .Mounts'* ]]; then
      if [[ -n ${FAKE_ACTUAL_STATE_ROOT:-} ]]; then
        printf '%s\\n' "$FAKE_ACTUAL_STATE_ROOT"
      fi
    elif [[ ${1:-} == --format ]]; then
      python3 -c 'import json,os,sys;root=os.environ.get("FAKE_ACTUAL_STATE_ROOT");mounts=([{"Type":"bind","Source":root,"Destination":"/tmp/manyforge-state"}] if root else [])+[{"Type":"bind","Source":os.environ["FAKE_WORKSPACE"],"Destination":"/workspace"}]; print(json.dumps({"container_id":os.environ.get("FAKE_ACTUAL_ID","d"*64),"manyforge_export_kind":"console_tail" if "console_tail" in sys.argv[1] else "legacy_state","image":"sha256:test","mounts":mounts,"state":{"status":"exited","running":os.environ.get("FAKE_SUMMARY_RUNNING")=="true","exit_code":0,"finished_at":"time"}},separators=(",",":")))' "$2"
      [[ ${FAKE_SUMMARY_FAIL:-false} != true ]] || exit 1
    elif [[ -n ${FAKE_OLDER_ROW:-} && "$*" == *"$FAKE_OLDER_ID"* ]]; then
      printf '[%s]\\n' "$FAKE_OLDER_ROW"
    elif [[ -n ${FAKE_BOUND_STATE_ROOT:-} ]]; then
      [[ ${FAKE_RUNNING_INSPECT_FAIL:-false} != true ]] || exit 1
      python3 -c 'import json,os;print(json.dumps([{"Id":"other-owned-container","State":{"Running":os.environ.get("FAKE_BOUND_STATUS","running")=="running","Paused":os.environ.get("FAKE_BOUND_STATUS")=="paused","Restarting":os.environ.get("FAKE_BOUND_STATUS")=="restarting"},"Mounts":[{"Type":"bind","Source":os.environ["FAKE_BOUND_STATE_ROOT"],"Destination":"/tmp/manyforge-state"}]}]))'
    else
      printf '[{"State":{"Status":"exited","Running":false}}]\\n'
    fi
    ;;
  container)
    [[ ${FAKE_LIST_FAIL:-false} != true ]] || exit 1
    if [[ "$*" == *manyforge.product* ]]; then
      # Running workbenches as "<name> <manyforge.product label>" lines.
      [[ -z ${FAKE_RUNNING_WORKBENCHES:-} ]] || printf '%s\\n' "$FAKE_RUNNING_WORKBENCHES"
    elif [[ "$*" == *--quiet* ]]; then
      if [[ "$*" == *status=running* ]]; then
        [[ -z ${FAKE_BOUND_STATE_ROOT:-} ]] || printf 'other-owned-container\\n'
      elif [[ -n ${FAKE_OLDER_ID:-} ]]; then
        printf '%s\\n' "$FAKE_OLDER_ID"
      fi
    elif [[ ${FAKE_CONTAINER_LISTED:-false} == true ]]; then
      printf '%s %s\\n' "${FAKE_ACTUAL_ID:-dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd}" "$MANYFORGE_DEV_CONTAINER_NAME"
    fi
    ;;
  image)
    if [[ ${1:-} == inspect && "$reference" == manyforge-handeye:* ]]; then
      [[ ${FAKE_HANDEYE_IMAGE_ABSENT:-false} != true ]]
      exit $?
    fi
    [[ ${1:-} != tag ]] || exit 0
    if [[ "$*" == *org.opencontainers.image.version* ]]; then
      printf '%s\n' "${FAKE_PRODUCT_IMAGE_VERSION:-}"
      exit 0
    fi
    # Absent until pulled; `-f {{.Id}}` reads the ID.
    if [[ ${FAKE_HELPER_IMAGE_ABSENT:-false} == true && "$*" == *-f* ]]; then
      exit 1
    fi
    [[ ${FAKE_IMAGE_ABSENT:-false} != true || -e "$FAKE_DOCKER_CALLS.pulled" ]] || exit 1
    printf '%s\\n' "${MANYFORGE_DEV_IMAGE:-sha256:0000000000000000000000000000000000000000000000000000000000000000}" ;;
  pull)
    if [[ "$reference" == ghcr.io/pastoriomarco/manyforge-handeye:* ]]; then
      [[ ${FAKE_HANDEYE_PULL_FAIL:-false} != true ]] || exit 1
    else
      : > "$FAKE_DOCKER_CALLS.pulled"
    fi
    ;;
  run)
    if [[ "$*" == *"-m manyforge_container_starter "* ]]; then
      [[ ${FAKE_STARTER_FAIL:-false} != true ]] || exit 1
      : > "$FAKE_DOCKER_STARTED.starter"
      printf 'starter-instance\\n'
      exit 0
    fi
    if [[ ${1:-} == --rm ]]; then
      # Dispatch scripts.lib.launcher_helper invocations in-process for unit tests.
      args=("$@")
      for ((i = 0; i < ${#args[@]}; i++)); do
        if [[ "${args[i]}" == "-m" && "${args[i+1]:-}" == "scripts.lib.launcher_helper" ]]; then
          helper_tmpdir=${TMPDIR:-}
          for ((j = 0; j < i; j++)); do
            if [[ "${args[j]}" == "-e" && "${args[j+1]:-}" == TMPDIR=* ]]; then
              helper_tmpdir=${args[j+1]#TMPDIR=}
            fi
          done
          [[ ${FAKE_EVIDENCE_WRITE_FAIL:-false} != true ]] || ulimit -f 16
          if [[ -n "$helper_tmpdir" ]]; then
            PYTHONPATH="$FAKE_WORKSPACE" TMPDIR="$helper_tmpdir" python3 -m scripts.lib.launcher_helper "${args[@]:i+2}"
          else
            PYTHONPATH="$FAKE_WORKSPACE" python3 -m scripts.lib.launcher_helper "${args[@]:i+2}"
          fi
          exit $?
        fi
      done
      printf 'native build output\\n'
      [[ ${FAKE_NATIVE_BUILD_FAIL:-false} != true ]] || exit 69
      exit 0
    fi
    : > "$FAKE_DOCKER_STARTED"
    args=("$@")
    mounted_state=""
    for ((i = 0; i < ${#args[@]}; i++)); do
      if [[ "${args[i]}" == "-v" && "${args[i+1]:-}" == *:/tmp/manyforge-state ]]; then
        mounted_state="${args[i+1]%:/tmp/manyforge-state}"
      fi
    done
    printf '%s\\n' "$mounted_state" > "$FAKE_DOCKER_STARTED.root"
    printf '%s\\n' "${FAKE_ACTUAL_ID:-dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd}"
    ;;
  exec)
    args=("$@")
    for ((i = 0; i < ${#args[@]}; i++)); do
      if [[ "${args[i]}" == "python3" && "${args[i+1]:-}" == "-m" && "${args[i+2]:-}" == "scripts.lib.launcher_helper" ]]; then
        sub_args=("${args[@]:i+3}")
        if [[ "${sub_args[0]:-}" == "bind-container" && "${sub_args[1]:-}" == "/tmp/manyforge-state" ]]; then
          actual_root=""
          if [[ -f "$FAKE_DOCKER_STARTED.root" ]]; then
            actual_root=$(<"$FAKE_DOCKER_STARTED.root")
          fi
          sub_args[1]="${actual_root:-${MANYFORGE_DEV_RUNTIME_STATE_ROOT:-$FAKE_ACTUAL_STATE_ROOT}}"
        fi
        PYTHONPATH="$FAKE_WORKSPACE" python3 -m scripts.lib.launcher_helper "${sub_args[@]}"
        exit $?
      fi
    done
    # frontend_ready: the frontend port check inside the container.
    [[ ${FAKE_FRONTEND_DOWN:-false} != true || "$*" != *create_connection* ]] || exit 1
    if [[ -n ${FAKE_EXEC_STATUS:-} ]]; then
      printf '%s\\n' "$FAKE_EXEC_STATUS"
    else
      printf '{"ready":true}\\n'
    fi
    ;;
  stop)
    [[ ${FAKE_STOP_FAIL:-false} != true ]] || exit 1
    if [[ "$reference" == starter-instance ]]; then
      rm -f "$FAKE_DOCKER_STARTED.starter"
      exit 0
    fi
    : > "$FAKE_DOCKER_STOPPED"
    ;;
  logs)
    if [[ ${1:-} == --follow ]]; then
      if [[ "$reference" == starter-instance ]]; then
        printf 'starting container starter\\n'
        [[ ${FAKE_STARTER_EXITS_BEFORE_READY:-false} != true ]] || exit 0
        fifo="$FAKE_DOCKER_CALLS.starter-follow"
        [[ -p "$fifo" ]] || mkfifo "$fifo"
        printf '%s\\n' "$$" > "$FAKE_DOCKER_CALLS.starter-follower-pid"
        printf 'manyforge_container_starter ready\\n'
        exec cat "$fifo"
      fi
      # The serve container's output: nothing once it has exited, else the
      # given lines or serve's ready line (dev-workbench.py _report_ready).
      [[ ${FAKE_EXIT_AFTER_RUN:-false} != true ]] || exit 0
      [[ ${FAKE_FOLLOW_HANGS:-false} != true ]] || exec sleep 30
      if [[ -n ${FAKE_FOLLOW_OUTPUT:-} ]]; then
        printf '%s\\n' "$FAKE_FOLLOW_OUTPUT"
      else
        printf 'starting Manager\\n{\\n  "ready": true,\\n  "timing": {\\n    "readiness_elapsed_seconds": 1.5\\n  },\\n  "url": "http://localhost:9000"\\n}\\n'
      fi
      exit 0
    fi
    [[ ${FAKE_LOGS_FAIL:-false} != true ]] || exit 1
    if [[ ${FAKE_EVIDENCE_WRITE_FAIL:-false} == true ]]; then
      # More log than the capture helper may write (its file-size limit is set
      # where it runs, below): its tail write fails after the summary is kept.
      python3 -c 'import sys;sys.stdout.buffer.write(b"x"*65536)'
      exit 0
    fi
    if [[ -n ${FAKE_LOG_BYTES:-} ]]; then
      python3 -c 'import os,sys;sys.stdout.buffer.write(b"x"*int(os.environ["FAKE_LOG_BYTES"])+b"END")'
    else
      printf 'preserved log\\n'
    fi
    ;;
  rm)
    [[ ${FAKE_REMOVE_FAIL:-false} != true ]] || exit 1
    : > "$FAKE_DOCKER_REMOVED"
    ;;
  *)
    printf 'unexpected fake docker command: %s\\n' "$command" >&2
    exit 98
    ;;
esac
""",
        encoding="utf-8",
    )
    docker.chmod(0o755)

    container_root = tmp_path / "container"
    state = container_root / "manyforge-state"
    (state / "installed-targets").mkdir(parents=True)
    (state / "manager").mkdir()
    (state / "manager" / "journal.sqlite3").write_text(
        "manager evidence", encoding="utf-8"
    )
    (state / "installed-targets" / "reproducible-binary").write_text(
        "large cache", encoding="utf-8"
    )
    for reproducible in ("raw-artifacts", "prepared-activations"):
        (state / "artifacts" / reproducible).mkdir(parents=True)
        (state / "artifacts" / reproducible / "large.blob").write_text(
            "reproducible input", encoding="utf-8"
        )
    planning = state / "execution-run" / "manyforge-retained-planning-0123"
    planning.mkdir(parents=True)
    (planning / "robot.stl").write_text("mesh", encoding="utf-8")
    (state / "execution-run" / "resolved-stop-base-plans").mkdir()
    (state / "execution-run" / "resolved-stop-base-plans" / "plan.json").write_text(
        "stop evidence", encoding="utf-8"
    )
    (state / "artifacts" / "programs").mkdir()
    (state / "artifacts" / "programs" / "program.json").write_text(
        "program evidence", encoding="utf-8"
    )

    # A workbench container always has its runtime root bind-mounted at
    # /tmp/manyforge-state (start runs it with that mount): by default the fake
    # container's runtime root is the seeded state above. Pass "" to model a
    # legacy container without it.
    settings.setdefault("FAKE_ACTUAL_STATE_ROOT", str(state))
    if settings.get("FAKE_ACTUAL_STATE_ROOT"):
        Path(settings["FAKE_ACTUAL_STATE_ROOT"]).mkdir(parents=True, exist_ok=True)
    docker_socket = tmp_path / "docker.sock"
    docker_socket.touch()
    environment = {
        **os.environ,
        "PATH": f"{fake_bin}:{os.environ['PATH']}",
        "MANYFORGE_DEV_DOCKER_SOCKET": str(docker_socket),
        "MANYFORGE_DEV_CACHE_BASE": str(tmp_path / "cache"),
        "FAKE_WORKSPACE": str(REPOSITORY_ROOT),
        "FAKE_DOCKER_CALLS": str(tmp_path / "docker-calls"),
        "FAKE_DOCKER_STOPPED": str(tmp_path / "docker-stopped"),
        "FAKE_DOCKER_REMOVED": str(tmp_path / "docker-removed"),
        "FAKE_DOCKER_STARTED": str(tmp_path / "docker-started"),
        **settings,
    }
    if "MANYFORGE_DEV_SITE_SETTINGS" not in settings:
        environment.pop("MANYFORGE_DEV_SITE_SETTINGS", None)
    return environment


def _run_launcher(
    tmp_path: Path, *arguments: str, **settings: str
) -> tuple[subprocess.CompletedProcess[str], dict[str, str]]:
    environment = _fake_docker_environment(tmp_path, **settings)
    completed = subprocess.run(
        ["/bin/bash", str(LAUNCHER), *arguments],
        cwd=REPOSITORY_ROOT,
        env=environment,
        capture_output=True,
        text=True,
        check=False,
    )
    return completed, environment


def test_stop_with_evidence_preserves_quiescent_state_and_removes_container(
    tmp_path: Path,
) -> None:
    completed, environment = _run_launcher(tmp_path, "stop", "--keep-evidence")

    assert completed.returncode == 0, completed.stderr
    prefix = "Evidence preserved at "
    evidence_line = next(
        line for line in completed.stdout.splitlines() if line.startswith(prefix)
    )
    evidence_path = Path(evidence_line.removeprefix(prefix))
    # Mount-based capture: evidence lands in the container's actual state mount.
    state = (tmp_path / "container" / "manyforge-state").resolve()
    assert evidence_path.parent == state / "evidence"
    assert re.fullmatch(r"\d{8}T\d{6}Z\.\d{9}", evidence_path.name)
    # The quiescent durable state stays in place in the mounted runtime root;
    # the capture adds only the bounded console tail and the stopped summary.
    assert (state / "manager/journal.sqlite3").read_text(
        encoding="utf-8"
    ) == "manager evidence"
    assert (state / "artifacts/programs/program.json").read_text(
        encoding="utf-8"
    ) == "program evidence"
    assert (
        state / "execution-run/resolved-stop-base-plans/plan.json"
    ).read_text(encoding="utf-8") == "stop evidence"
    assert {entry.name for entry in evidence_path.iterdir()} == {
        "docker.log", "docker-inspect.json"
    }
    assert (evidence_path / "docker.log").read_text(encoding="utf-8") == (
        "preserved log\n"
    )
    inspection = (evidence_path / "docker-inspect.json").read_text(encoding="utf-8")
    assert '"status":"exited"' in inspection
    assert '"image":"sha256:test"' in inspection
    assert '"mounts":' in inspection
    assert "environment" not in inspection.lower()
    assert Path(environment["FAKE_DOCKER_REMOVED"]).exists()

    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text(
        encoding="utf-8"
    ).splitlines()
    assert not any(call.startswith("cp ") for call in calls)
    summary_index = next(
        index for index, call in enumerate(calls)
        if call.startswith("inspect --format {\"container_id\"")
    )
    logs_index = next(
        index for index, call in enumerate(calls) if call.startswith("logs ")
    )
    remove_index = next(
        index for index, call in enumerate(calls) if call.startswith("rm ")
    )
    assert summary_index < logs_index < remove_index
    # Removal is the last container mutation; only the read-only root check of
    # the quiescent rotation follows it.
    assert not any(
        call.startswith(("stop ", "logs ", "rm ", "run "))
        for call in calls[remove_index + 1:]
    )


def test_stop_with_evidence_refuses_to_copy_if_container_is_still_running(
    tmp_path: Path,
) -> None:
    completed, environment = _run_launcher(
        tmp_path, "stop", "--keep-evidence", FAKE_STILL_RUNNING="true"
    )

    assert completed.returncode == 69
    assert "still running; no evidence was copied" in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text(encoding="utf-8")
    assert "cp " not in calls
    assert "rm " not in calls


def test_stop_with_evidence_does_not_mask_docker_stop_failure(tmp_path: Path) -> None:
    completed, environment = _run_launcher(
        tmp_path, "stop", "--keep-evidence", FAKE_STOP_FAIL="true"
    )

    assert completed.returncode == 69
    assert "Failed to stop the development workbench" in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text(encoding="utf-8")
    assert "cp " not in calls
    assert "rm " not in calls


@pytest.mark.parametrize("failure_setting", ["FAKE_EVIDENCE_WRITE_FAIL", "FAKE_LOGS_FAIL"])
def test_stop_with_evidence_keeps_stopped_container_and_partial_copy_on_failure(
    tmp_path: Path, failure_setting: str
) -> None:
    completed, environment = _run_launcher(
        tmp_path, "stop", "--keep-evidence", **{failure_setting: "true"}
    )

    assert completed.returncode == 69
    assert "Partial evidence:" in completed.stderr
    assert "capture failed, container retained" in completed.stderr
    assert not Path(environment["FAKE_DOCKER_REMOVED"]).exists()
    # Each injection fails its own step: the evidence write, or docker logs.
    if failure_setting == "FAKE_EVIDENCE_WRITE_FAIL":
        assert "Could not write console tail" in completed.stderr
    partials = list((tmp_path / "container/manyforge-state/evidence").glob("*.partial"))
    assert len(partials) == 1
    assert (partials[0] / "docker-inspect.json").is_file()
    assert not (partials[0] / "docker.log").exists()


def test_stop_with_evidence_reports_remove_failure_after_completed_snapshot(
    tmp_path: Path,
) -> None:
    completed, environment = _run_launcher(
        tmp_path, "stop", "--keep-evidence", FAKE_REMOVE_FAIL="true"
    )

    assert completed.returncode == 69
    assert "Evidence was preserved at " in completed.stderr
    assert "could not be removed" in completed.stderr
    assert not Path(environment["FAKE_DOCKER_REMOVED"]).exists()
    evidence_entries = list((tmp_path / "container/manyforge-state/evidence").iterdir())
    assert len(evidence_entries) == 1
    assert not evidence_entries[0].name.endswith(".partial")


def test_stop_with_evidence_fails_clearly_when_container_is_absent(
    tmp_path: Path,
) -> None:
    completed, _environment = _run_launcher(
        tmp_path,
        "stop",
        "--keep-evidence",
        FAKE_CONTAINER_PRESENT="false",
    )

    assert completed.returncode == 69
    assert "container does not exist" in completed.stderr
    assert not (tmp_path / "cache" / "evidence").exists()


def test_plain_stop_reports_failed_stop_without_deleting(tmp_path: Path) -> None:
    completed, _environment = _run_launcher(
        tmp_path,
        "stop",
        FAKE_STOP_FAIL="true",
        FAKE_REMOVE_FAIL="true",
    )

    assert completed.returncode == 69
    assert "Failed to stop" in completed.stderr


@pytest.mark.parametrize("explicit_ros_flag", [False, True])
@pytest.mark.parametrize("selection", [[], ["--bootstrap-project", "examples/first.scenario"],
                                       ["--project", "examples/authored.scenario"]])
@pytest.mark.parametrize("container_name", ["manyforge-development-workbench", "isolated-workbench"])
@pytest.mark.parametrize("experiment_enabled", [False, True])
def test_start_preserves_ros_topology_by_default_and_refuses_removed_flag(
    tmp_path: Path, explicit_ros_flag: bool, selection: list[str], container_name: str,
    experiment_enabled: bool,
) -> None:
    environment = _fake_docker_environment(tmp_path)
    experiments = {
        "MANYFORGE_EXPERIMENTAL_MIDTICK_STAMP": "1",
        "MANYFORGE_EXPERIMENTAL_V0_PAYLOAD": "0",
        "MANYFORGE_EXPERIMENTAL_SCHEDULED_SPRING_BACK_FAST": "0",
        "MANYFORGE_EXPERIMENTAL_RELEASE_TIMER_LATENCY_MS": "1.5",
        "MANYFORGE_EXPERIMENTAL_REPLACEMENT_START_ALLOWANCE_MS": "30",
    }
    for name, value in experiments.items():
        environment.pop(name, None)
        if experiment_enabled:
            environment[name] = value
    for name in [name for name in environment if name.startswith("MANYFORGE_AI_")]:
        environment.pop(name)
    if experiment_enabled:
        environment["MANYFORGE_AI_CHAT_TOKEN"] = "secret-token-value"
    # Fast DDS defaults to UDP only in the workbench; an explicit value is kept.
    environment.pop("FASTDDS_BUILTIN_TRANSPORTS", None)
    if experiment_enabled:
        environment["FASTDDS_BUILTIN_TRANSPORTS"] = "DEFAULT"
    workspace = tmp_path / "workspace"
    launcher = workspace / "scripts" / LAUNCHER.name
    launcher.parent.mkdir(parents=True)
    launcher.write_text(LAUNCHER.read_text(encoding="utf-8"), encoding="utf-8")
    _copy_retention_helper(launcher)
    docker = tmp_path / "bin/docker"
    docker.write_text(
        """#!/usr/bin/env bash
set -euo pipefail
printf '%s\\n' "$*" >> "$FAKE_DOCKER_CALLS"
case "$1" in
  image) printf 'sha256:test\\n' ;;
  container) ;;
  run)
    if [[ "$*" == *"-m manyforge_container_starter "* ]]; then
      printf 'starter-instance\\n'
      exit 0
    fi
    if [[ $2 == --rm ]]; then
      shift
      args=("$@")
      for ((i = 0; i < ${#args[@]}; i++)); do
        if [[ "${args[i]}" == "-m" && "${args[i+1]:-}" == "scripts.lib.launcher_helper" ]]; then
          PYTHONPATH="$FAKE_WORKSPACE" python3 -m scripts.lib.launcher_helper "${args[@]:i+2}"
          exit $?
        fi
      done
      exit 0
    fi
    : > "$FAKE_DOCKER_STARTED"
    shift
    args=("$@")
    mounted_state=""
    for ((i = 0; i < ${#args[@]}; i++)); do
      if [[ "${args[i]}" == "-v" && "${args[i+1]:-}" == *:/tmp/manyforge-state ]]; then
        mounted_state="${args[i+1]%:/tmp/manyforge-state}"
      fi
    done
    printf '%s\\n' "$mounted_state" > "$FAKE_DOCKER_STARTED.root"
    printf '%s\\n' "${FASTDDS_BUILTIN_TRANSPORTS-unset}" > "$FAKE_DOCKER_STARTED.transports"
    printf 'dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd\\n' ;;
  inspect)
    [[ -e "$FAKE_DOCKER_STARTED" ]] || exit 1
    printf 'true\\n'
    ;;
  exec)
    shift
    args=("$@")
    for ((i = 0; i < ${#args[@]}; i++)); do
      if [[ "${args[i]}" == "python3" && "${args[i+1]:-}" == "-m" && "${args[i+2]:-}" == "scripts.lib.launcher_helper" ]]; then
        sub_args=("${args[@]:i+3}")
        if [[ "${sub_args[0]:-}" == "bind-container" && "${sub_args[1]:-}" == "/tmp/manyforge-state" ]]; then
          actual_root=$(<"$FAKE_DOCKER_STARTED.root")
          sub_args[1]="$actual_root"
        fi
        PYTHONPATH="$FAKE_WORKSPACE" python3 -m scripts.lib.launcher_helper "${sub_args[@]}"
        exit $?
      fi
    done
    if [[ "$*" == *"scripts/dev-workbench.py"* ]]; then
      printf '{"ready":true,"unavailable_reasons":[]}\\n'
    fi
    ;;
  logs)
    if [[ "${@: -1}" == starter-instance ]]; then
      printf 'manyforge_container_starter ready\\n'
      exit 0
    fi
    printf '{\\n  "classification": "development workbench; repository source",\\n  "ready": true,\\n  "url": "http://localhost:3000"\\n}\\n'
    ;;
  *) exit 98 ;;
esac
""",
        encoding="utf-8",
    )
    environment.update(
        FAKE_DOCKER_STARTED=str(tmp_path / "docker-started"),
        ROS_STATIC_PEERS="orin;laptop",
        ROS_DOMAIN_ID="17",
        RMW_IMPLEMENTATION="rmw_fastrtps_cpp",
        MANYFORGE_ROS2_CONTROL_BUILD_TESTING="ON",
        MANYFORGE_ROS_DEPENDENCY_SETUP_SCRIPTS="/qualified/first.bash:/qualified/second.bash",
        MANYFORGE_DEV_IMAGE="current-ros-image",
        MANYFORGE_DEV_CONTAINER_NAME=container_name,
    )
    arguments = ["start", *(["--ros2-control"] if explicit_ros_flag else []), *selection]
    completed = subprocess.run(
        ["/bin/bash", str(launcher), *arguments], cwd=workspace,
        env=environment, capture_output=True, text=True, check=False,
    )
    if explicit_ros_flag:
        assert completed.returncode == 64
        assert "Usage:" in completed.stderr
        assert not Path(environment["FAKE_DOCKER_CALLS"]).exists()
        return
    assert completed.returncode == 0, completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    command = next(call for call in calls if call.startswith("run -d "))
    # Native builds run first, in the serve container's image, identity, build
    # inputs and source/cache mounts, without the runtime state.
    build = next(call for call in calls if call.startswith("run --rm "))
    assert calls.index(build) < calls.index(command)
    assert build.endswith("sha256:test python3 scripts/dev-workbench.py build")
    for shared in (f"--user {os.getuid()}:{os.getgid()}", "--env HOME=/runner/home",
                   "--env MANYFORGE_BUILD_DIR=/runner/build", f"-v {workspace}:/workspace",
                   f"-v {tmp_path / 'cache/images/test'}:/runner", "--network host",
                   f"-v {tmp_path / 'cache/images/test/node_modules'}:/workspace/manyforge_composer/frontend/node_modules",
                   "--env MANYFORGE_ROS2_CONTROL_BUILD_TESTING",
                   "--env MANYFORGE_ROS_DEPENDENCY_SETUP_SCRIPTS", "-e MANYFORGE_DEV_BUILD_JOBS="):
        assert shared in build and shared in command
    assert "/tmp/manyforge-state" not in build and "MANYFORGE_DEV_COLD_SESSION_ID" not in build
    for name in experiments:
        assert (f"--env {name}" in command) is experiment_enabled
    assert ("--env MANYFORGE_AI_CHAT_TOKEN" in command) is experiment_enabled
    assert "secret-token-value" not in command
    assert os.access(workspace, os.W_OK)
    assert f"-v {workspace}:/workspace" in command
    runtime_root = tmp_path / "cache/runtime" / container_name
    assert f"-v {runtime_root}:/tmp/manyforge-state" in command
    assert runtime_root.is_dir()
    selected = json.loads((runtime_root / "current/session.json").read_text())
    assert re.fullmatch(r"[0-9a-f]{32}", selected["session_id"])
    assert f"-e MANYFORGE_DEV_COLD_SESSION_ID={selected['session_id']}" in command
    assert "--network host" in command
    assert "--label manyforge.dev.ros2-control=true" in command
    assert command.endswith(
        "sha256:test python3 scripts/dev-workbench.py serve" +
        (" " + " ".join(selection) if selection else "")
    )
    for name in ("ROS_DOMAIN_ID", "RMW_IMPLEMENTATION", "ROS_STATIC_PEERS",
                 "FASTDDS_BUILTIN_TRANSPORTS",
                 "MANYFORGE_ROS2_CONTROL_BUILD_TESTING", "MANYFORGE_ROS_DEPENDENCY_SETUP_SCRIPTS"):
        assert f"--env {name}" in command
    assert f"--user {os.getuid()}:{os.getgid()}" in command
    assert "--env HOME=/runner/home" in command
    assert "--env MANYFORGE_BUILD_DIR=/runner/build" in command
    cache_root = tmp_path / "cache/images/test"
    for directory in ("home", "build", "node_modules"):
        assert (cache_root / directory).is_dir()
        assert (cache_root / directory).stat().st_uid == os.getuid()
    assert "launch-isaac" not in command
    assert "ROS_STATIC_PEERS=orin;laptop" not in command
    transports = Path(environment["FAKE_DOCKER_STARTED"] + ".transports").read_text().strip()
    assert transports == ("DEFAULT" if experiment_enabled else "UDPv4")


def test_developer_start_forwards_explicit_site_settings(tmp_path: Path) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    inputs = tmp_path / "site-inputs"
    inputs.mkdir()
    site = inputs / "manyforge.site.json"
    site.write_text(
        '{"schema":"manyforge.site.v2","device_addresses":{"lite6_main":"192.168.1.31"}}\n',
        encoding="utf-8",
    )
    environment = _fake_docker_environment(
        tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]),
        FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_IMAGE="sha256:test",
        MANYFORGE_DEV_SITE_SETTINGS=str(site),
    )
    completed = subprocess.run(
        ["/bin/bash", str(launcher), "start"],
        cwd=launcher.parents[1],
        env=environment,
        capture_output=True,
        text=True,
        check=False,
    )

    assert completed.returncode == 0, completed.stderr
    command = next(
        call
        for call in Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
        if call.startswith("run -d ")
    )
    assert command.count(f"-v {inputs}:{inputs}:ro") == 1
    assert command.endswith(
        "sha256:test python3 scripts/dev-workbench.py serve "
        f"--site-settings {site}"
    )


@pytest.mark.parametrize("variable, member", [
    ("MANYFORGE_LOG_EVIDENCE_MIN_FREE_BYTES", "disk_always_free_bytes"),
])
def test_start_refuses_the_removed_disk_variables(tmp_path: Path, variable: str, member: str) -> None:
    completed, environment = _run_launcher(
        tmp_path, "start", FAKE_CONTAINER_PRESENT="false", MANYFORGE_DEV_IMAGE="sha256:test",
        **{variable: "10"},
    )
    assert completed.returncode == 64
    assert (f"{variable} is no longer read: set {member} in the site settings file "
            "(MANYFORGE_DEV_SITE_SETTINGS) and unset the variable") in completed.stderr
    # Refused before Docker is asked anything.
    assert not Path(environment["FAKE_DOCKER_CALLS"]).exists()


@pytest.mark.parametrize("contents, accepted", [
    ({"schema": "manyforge.site.v1", "device_addresses": {}}, True),
    ({"schema": "manyforge.site.v2", "disk_always_free_bytes": 0,
      "disk_machine_minimum_bytes": 0}, True),
    ({"schema": "manyforge.site.v1", "disk_always_free_bytes": 0}, False),
])
def test_start_reads_the_site_file_versions_and_disk_limits(tmp_path: Path, contents: dict, accepted: bool) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    site = tmp_path / "manyforge.site.json"
    site.write_text(json.dumps(contents))
    environment = _fake_docker_environment(
        tmp_path, FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_SITE_SETTINGS=str(site),
    )
    completed = subprocess.run(
        ["bash", str(launcher), "start"], cwd=launcher.parents[1],
        env=environment, capture_output=True, text=True, check=False,
    )
    if accepted:
        assert completed.returncode == 0, completed.stderr
    else:
        assert completed.returncode == 64
        assert ("project_folder_invalid: site settings disk_always_free_bytes needs schema manyforge.site.v2: "
                "change the first line's schema to manyforge.site.v2; no other change is needed") in completed.stderr


@pytest.mark.parametrize("setting", ["relative/site.json", "/missing/manyforge.site.json"])
def test_developer_start_refuses_unavailable_site_settings(
    tmp_path: Path, setting: str
) -> None:
    completed, environment = _run_launcher(
        tmp_path,
        "start",
        FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_IMAGE="sha256:test",
        MANYFORGE_DEV_SITE_SETTINGS=setting,
    )

    assert completed.returncode == 64
    assert "Development site settings" in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert not any(call.startswith("run -d ") for call in calls)
@pytest.mark.parametrize("same_root", [False, True])
def test_start_refuses_shared_live_state_but_allows_another_root(tmp_path: Path, same_root: bool) -> None:
    launcher = LAUNCHER if same_root else _copy_writable_launcher(tmp_path)
    state_root = tmp_path / "owned-state"
    environment = _fake_docker_environment(tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]), MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(state_root),
        FAKE_BOUND_STATE_ROOT=str(state_root if same_root else tmp_path / "another-state"))
    completed = subprocess.run(["bash", str(launcher), "start"], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False)
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    if same_root:
        assert completed.returncode == 69
        assert "Refusing overlapping live ManyForge state root" in completed.stderr
        assert not any(call.startswith("run -d ") for call in calls)
        assert not state_root.exists()
    else:
        assert completed.returncode == 0, completed.stderr
        assert f"-v {state_root}:/tmp/manyforge-state" in next(call for call in calls if call.startswith("run -d "))


def test_start_mounts_external_project_folders_with_stable_composer_roots(tmp_path: Path) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    folders = [
        tmp_path / parent / "user projects" for parent in ("first, group", "second", "third")
    ]
    for folder in folders:
        folder.mkdir(parents=True)
    site = tmp_path / "manyforge.site.json"
    site.write_text(json.dumps({"schema": "manyforge.site.v2", "project_folders": list(map(str, folders))}))
    environment = _fake_docker_environment(
        tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_SITE_SETTINGS=str(site),
    )
    completed = subprocess.run(
        ["bash", str(launcher), "start"], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 0, completed.stderr
    command = next(
        line for line in Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
        if line.startswith("run -d ")
    )
    roots = ["/projects/user projects", "/projects/user projects-2", "/projects/user projects-3"]
    for folder, root in zip(folders, roots):
        assert f"-v {folder}:{root}" in command
    assert f"-e MANYFORGE_DEV_PROJECT_ROOTS={','.join(roots)}" in command
    mappings = [
        {"hostPath": str(folder), "containerPath": root}
        for folder, root in zip(folders, roots)
    ]
    assert (
        "-e MANYFORGE_PROJECT_ROOT_MAPPINGS=" + json.dumps(mappings, separators=(",", ":"))
    ) in command


def test_start_accepts_site_without_project_folders(tmp_path: Path) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    site = tmp_path / "manyforge.site.json"
    site.write_text(json.dumps({"schema": "manyforge.site.v2", "device_addresses": {}}))
    environment = _fake_docker_environment(
        tmp_path, FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_SITE_SETTINGS=str(site),
    )
    completed = subprocess.run(
        ["bash", str(launcher), "start"], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 0, completed.stderr
    command = next(
        line for line in Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
        if line.startswith("run -d ")
    )
    assert "MANYFORGE_DEV_PROJECT_ROOTS" not in command


@pytest.mark.parametrize("folder", ["relative/folder", "/nonexistent/project/folder"])
def test_start_refuses_unavailable_project_folders(tmp_path: Path, folder: str) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    site = tmp_path / "manyforge.site.json"
    site.write_text(json.dumps({"schema": "manyforge.site.v2", "project_folders": [folder]}))
    environment = _fake_docker_environment(
        tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_SITE_SETTINGS=str(site),
    )
    completed = subprocess.run(
        ["bash", str(launcher), "start"], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 64
    assert "project_folder_invalid" in completed.stderr
    assert "existing absolute directory" in completed.stderr
    assert not any(
        line.startswith("run -d ") for line in Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    )


@pytest.mark.parametrize("name", ["project,one", " leading", "trailing ", "trailing\u00a0", "project:one"])
def test_start_refuses_project_folder_names_unsupported_by_root_encoding(
    tmp_path: Path, name: str,
) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    folder = tmp_path / name
    folder.mkdir()
    site = tmp_path / "manyforge.site.json"
    site.write_text(json.dumps({"schema": "manyforge.site.v2", "project_folders": [str(folder)]}))
    environment = _fake_docker_environment(
        tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_SITE_SETTINGS=str(site),
    )
    completed = subprocess.run(
        ["bash", str(launcher), "start"], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 64
    assert "project_folder_invalid" in completed.stderr
    assert "':'" in completed.stderr
    assert not any(
        line.startswith("run -d ") for line in Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    )


def test_start_refuses_colon_in_project_folder_parent(tmp_path: Path) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    folder = tmp_path / "parent:one" / "projects"
    folder.mkdir(parents=True)
    site = tmp_path / "manyforge.site.json"
    site.write_text(json.dumps({"schema": "manyforge.site.v2", "project_folders": [str(folder)]}))
    environment = _fake_docker_environment(
        tmp_path, FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_SITE_SETTINGS=str(site),
    )
    completed = subprocess.run(
        ["bash", str(launcher), "start"], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 64
    assert "project_folder_invalid" in completed.stderr and "':'" in completed.stderr
    assert not any(
        line.startswith("run -d ") for line in Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    )


@pytest.mark.parametrize("contents", [
    "{invalid json", "[]", "{}", '{"schema": "wrong"}',
    '{"schema": "manyforge.site.v2", "unknown": true}',
    '{"schema": "manyforge.site.v2", "project_folders": "not-a-list"}',
])
def test_start_refuses_invalid_project_folder_site_settings(tmp_path: Path, contents: str) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    site = tmp_path / "manyforge.site.json"
    site.write_text(contents)
    environment = _fake_docker_environment(
        tmp_path, FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_SITE_SETTINGS=str(site),
    )
    completed = subprocess.run(
        ["bash", str(launcher), "start"], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 64
    assert "project_folder_invalid" in completed.stderr
    if contents == "{invalid json":
        assert "site settings file must be JSON" in completed.stderr
    assert not any(
        line.startswith("run -d ") for line in Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    )


def test_start_refuses_duplicate_project_folders(tmp_path: Path) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    folder = tmp_path / "projects"
    folder.mkdir()
    site = tmp_path / "manyforge.site.json"
    site.write_text(json.dumps({
        "schema": "manyforge.site.v2", "project_folders": [str(folder), str(folder)],
    }))
    environment = _fake_docker_environment(
        tmp_path, FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_SITE_SETTINGS=str(site),
    )
    completed = subprocess.run(
        ["bash", str(launcher), "start"], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 64
    assert "project_folder_invalid" in completed.stderr and "project_folders repeats" in completed.stderr
    assert not any(
        line.startswith("run -d ") for line in Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    )


def test_start_does_not_infer_unique_state_root_from_failed_inspection(tmp_path: Path) -> None:
    completed, environment = _run_launcher(tmp_path, "start", MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false", FAKE_BOUND_STATE_ROOT=str(tmp_path / "another-state"),
        FAKE_RUNNING_INSPECT_FAIL="true")
    assert completed.returncode == 69
    assert not any(call.startswith("run -d ") for call in Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines())


@pytest.mark.parametrize("binding", ["same", "ancestor", "descendant", "prefix_sibling"])
def test_cold_start_requires_no_overlapping_live_bind_before_session_rotation(tmp_path, binding):
    launcher = _copy_writable_launcher(tmp_path)
    root = tmp_path / "runtime" / "selected"
    root.mkdir(parents=True)
    protected = root / "program-cycle.sqlite3"
    if binding != "prefix_sibling":
        protected.write_bytes(b"old cycle including unresolved effects")
    bound = {"same": root, "ancestor": root.parent,
             "descendant": root / "execution-state", "prefix_sibling": root.with_name("selected-other")}[binding]
    environment = _fake_docker_environment(tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]), MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false", MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(root),
        FAKE_BOUND_STATE_ROOT=str(bound))
    result = subprocess.run(["bash", str(launcher), "start"], env=environment,
        cwd=REPOSITORY_ROOT, capture_output=True, text=True, check=False)
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    if binding == "prefix_sibling":
        assert result.returncode == 0, result.stderr
        assert any(call.startswith("run ") for call in calls)
        # No overlapping mount is present. A genuinely fresh root needs no
        # predecessor proof; nonempty unknown legacy roots remain protected.
        assert (root / "current/session.json").is_file()
        assert not (root / "previous-runs").exists()
    else:
        assert result.returncode == 69
        assert "overlapping live ManyForge state root" in result.stderr
        assert protected.read_bytes() == b"old cycle including unresolved effects"
        assert not (root / "current").exists()
        assert not any(call.startswith("run -d ") for call in calls)


def test_plain_container_removal_keeps_live_durable_state_files(tmp_path: Path) -> None:
    state_root = tmp_path / "cache/runtime/manyforge-development-workbench"
    journal = state_root / "execution-state/operation-journal.sqlite3"
    journal.parent.mkdir(parents=True)
    journal.write_bytes(b"existing durable evidence")
    # The container's state mount is this runtime root, as start creates it.
    completed, _ = _run_launcher(tmp_path, "stop", FAKE_ACTUAL_STATE_ROOT=str(state_root))
    assert completed.returncode == 0, completed.stderr
    assert list((state_root / "evidence").glob("*/docker.log"))
    assert journal.read_bytes() == b"existing durable evidence"


@pytest.mark.parametrize("container_name", ["../foreign", "nested/name"])
def test_invalid_container_name_refuses_before_creating_state(tmp_path: Path, container_name: str) -> None:
    completed, environment = _run_launcher(tmp_path, "start", MANYFORGE_DEV_CONTAINER_NAME=container_name)
    assert completed.returncode == 64
    assert "Invalid Docker container name" in completed.stderr
    assert not (tmp_path / "cache").exists()
    assert not Path(environment["FAKE_DOCKER_CALLS"]).exists()


def test_ros_start_refuses_an_existing_native_workbench(tmp_path: Path) -> None:
    environment = _fake_docker_environment(tmp_path, FAKE_ROS_LABEL="false")

    completed = subprocess.run(
        ["/bin/bash", str(LAUNCHER), "start",
         "--bootstrap-project", "examples/first.scenario"],
        cwd=REPOSITORY_ROOT, env=environment, capture_output=True, text=True,
        check=False,
    )
    assert completed.returncode == 69
    assert "different runtime capabilities" in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text()
    assert "run " not in calls


@pytest.mark.parametrize("arguments,error", [
    (["--bootstrap-project", "first", "--project", "second"],
     "excludes --project"),
])
def test_invalid_ros_selection_is_refused_before_docker(
    tmp_path: Path, arguments: list[str], error: str
) -> None:
    completed, environment = _run_launcher(tmp_path, "start", *arguments)
    assert completed.returncode == 64
    assert error in completed.stderr
    assert not Path(environment["FAKE_DOCKER_CALLS"]).exists()


def _g_environment(tmp_path, **settings):
    return _fake_docker_environment(tmp_path,
        MANYFORGE_DEV_CONTAINER_NAME="manyforge-g-fixture",
        MANYFORGE_DEV_IMAGE="sha256:" + "e" * 64,
        MANYFORGE_DEV_LAUNCH_INSTANCE_ID="isaac-fixture",
        MANYFORGE_DEV_LAUNCH_INPUT_DIGEST="a" * 64,
        MANYFORGE_DEV_EXPECTED_CONTAINER_ID="d" * 64,
        MANYFORGE_DEV_EVIDENCE_ROOT=str(tmp_path / "single-evidence-root"),
        **settings)


def _invoke_g(environment, *arguments, launcher=LAUNCHER):
    return subprocess.run(["bash", str(launcher), *arguments], cwd=launcher.parents[1],
                          env=environment, capture_output=True, text=True, check=False)


def test_g_plain_stop_exports_exact_container_logs_before_removal(tmp_path):
    environment = _g_environment(tmp_path)
    completed = _invoke_g(environment, "stop")
    assert completed.returncode == 0, completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert not any(c.startswith("cp ") for c in calls)
    assert calls.index("logs --timestamps " + "d" * 64) < calls.index("rm " + "d" * 64)
    assert not any(c.startswith(("stop ", "logs ", "rm ", "run "))
                   for c in calls[calls.index("rm " + "d" * 64) + 1:])
    state = tmp_path / "container/manyforge-state"
    evidence = next((state / "evidence").iterdir())
    assert not (evidence / "docker-logs-reference.txt").exists()
    assert (evidence / "docker.log").read_text() == "preserved log\n"
    assert json.loads((evidence / "docker-inspect.json").read_text())["container_id"] == "d" * 64
    assert (state / "manager/journal.sqlite3").read_text() == "manager evidence"


@pytest.mark.parametrize("operation", ["stop", "reuse_exited"])
def test_g_export_failure_keeps_container_and_never_starts_replacement(tmp_path, operation):
    environment = _g_environment(tmp_path, FAKE_EVIDENCE_WRITE_FAIL="true", FAKE_INITIAL_EXITED="true")
    completed = _invoke_g(environment, *(["stop"] if operation == "stop" else ["start"]))
    assert completed.returncode == 69, completed.stderr
    assert "capture failed, container retained" in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert "logs --timestamps " + "d" * 64 in calls
    assert not any(c.startswith(("rm ", "run -d ")) for c in calls)
    assert not Path(environment["FAKE_DOCKER_REMOVED"]).exists()
    assert len(list((tmp_path / "container/manyforge-state/evidence").glob("*.partial"))) == 1


def test_g_failed_start_returns_exact_metadata_and_leaves_ros_client_for_owner_cleanup(tmp_path):
    environment = _g_environment(tmp_path, FAKE_CONTAINER_PRESENT="false", FAKE_EXIT_AFTER_RUN="true")
    # Keep scratch on the repository's mounted filesystem, independently of the
    # invoking user's HOME. Production rejects /tmp and tmpfs; no bypass is used.
    with tempfile.TemporaryDirectory(prefix="manyforge-launcher-fixture-", dir=REPOSITORY_ROOT) as persistent:
        install = tmp_path / "qualified-package"
        install.mkdir()
        workspace = tmp_path / "workspace"
        launcher = workspace / "scripts/compose-dev.sh"
        launcher.parent.mkdir(parents=True)
        launcher.write_text(LAUNCHER.read_text())
        _copy_retention_helper(launcher)
        environment.update(MANYFORGE_DEV_RUNTIME_STATE_ROOT=persistent,
            MANYFORGE_DEV_OPERATOR_INSTALL_ROOT=str(install), MANYFORGE_DEV_OPERATOR_CELL_ID="fixture_cell",
            MANYFORGE_DEV_OPERATOR_ADMISSION="canonical-empty-admission.fixture_cell.json",
            MANYFORGE_DEV_OPERATOR_PACKAGE_SHA256="b" * 64, ROS_DOMAIN_ID="17", ROS_STATIC_PEERS="one;two")
        completed = _invoke_g(environment, "start", launcher=launcher)
    assert completed.returncode == 69, completed.stderr
    row = json.loads(completed.stdout)
    assert row["container_id"] == "d" * 64 and row["running"] is False
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    command = next(c for c in calls if c.startswith("run -d "))
    assert "--network host" in command
    assert "--log-driver json-file" in command and "--log-opt max-size=50m --log-opt max-file=3" in command
    assert "--env ROS_DOMAIN_ID" in command and "--env ROS_STATIC_PEERS" in command
    assert f"-v {persistent}:/tmp/manyforge-state" in command
    assert "--operator-runtime" in command and "--composer-port 9000 --composer-bind-host 0.0.0.0" in command
    assert "--project" not in command and "npm" not in command and "Vite" not in command
    # Composer serves the built GUI: the build step builds it from the source.
    build = next(c for c in calls if c.startswith("run --rm "))
    assert build.endswith("python3 scripts/dev-workbench.py build --frontend")
    assert not any(c.startswith(("stop ", "cp ", "rm ")) for c in calls)


@pytest.mark.parametrize("operation", ["stop", "start", "status"])
def test_g_refuses_foreign_occurrence_without_mutation(tmp_path, operation):
    environment = _g_environment(tmp_path, FAKE_ACTUAL_ID="f" * 64)
    completed = _invoke_g(environment, operation)
    assert completed.returncode != 0
    assert "Refusing foreign" in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert not any(c.startswith(("run ", "stop ", "cp ", "rm ", "exec ")) for c in calls)


@pytest.mark.parametrize("expected_id", ["", "d" * 64])
def test_g_failed_inspect_does_not_claim_absence_for_listed_name_or_id(tmp_path, expected_id):
    environment = _g_environment(tmp_path, FAKE_INSPECT_FAIL="true", FAKE_CONTAINER_LISTED="true")
    environment["MANYFORGE_DEV_EXPECTED_CONTAINER_ID"] = expected_id
    completed = _invoke_g(environment, "status")
    assert completed.returncode == 75
    assert completed.stdout == ""
    assert "listed occurrence" in completed.stderr


def test_g_daemon_list_failure_is_unknown_not_absent(tmp_path):
    environment = _g_environment(tmp_path, FAKE_INSPECT_FAIL="true", FAKE_LIST_FAIL="true")
    completed = _invoke_g(environment, "status")
    assert completed.returncode != 0 and completed.stdout == ""


def test_g_exited_status_crosses_real_ssh_boundary_as_authenticated_facts(tmp_path, monkeypatch):
    from manyforge_operator.isaac import IsaacLauncher, IsaacLauncherConfig, RemoteNativeConfig

    environment = _g_environment(tmp_path, FAKE_INITIAL_EXITED="true")
    workspace = tmp_path / "workspace"
    launcher_path = workspace / "scripts/compose-dev.sh"
    launcher_path.parent.mkdir(parents=True)
    launcher_path.write_text(LAUNCHER.read_text())
    # Exercise _ssh's subprocess/nonzero policy with the real compose command;
    # the fixture SSH transport executes locally and the Docker daemon is fake.
    ssh = tmp_path / "ssh"
    ssh.write_text('#!/bin/bash\nexec bash -c "${@: -1}"\n')
    ssh.chmod(0o755)
    for name, value in environment.items():
        if name.startswith("FAKE_") or name == "PATH":
            monkeypatch.setenv(name, value)
    remote = RemoteNativeConfig(target="fixture", source_root=str(workspace),
        manager_executable="/qualified/manager", install_root="/qualified/package",
        node_catalog_path="/qualified/nodes", alarm_catalog_path="/qualified/alarms",
        state_root="/srv/state",
        # The operator defaults were removed: hosts and paths are explicit inputs.
        advertised_host="runtime-host", bridge_state_root="/srv/manyforge/bridge-state",
        ros_setup_script="/opt/ros/lyrical/setup.bash",
        ros_environment_script="/qualified/topology.sh", package_aggregate_sha256="a" * 64,
        compiler_build_manifest_sha256="b" * 64, node_environment_sha256="c" * 64,
        container_image_id=environment["MANYFORGE_DEV_IMAGE"], container_name=environment["MANYFORGE_DEV_CONTAINER_NAME"],
        cache_root=str(tmp_path / "cache"), runtime_root="/srv/runtime", evidence_root=str(tmp_path / "evidence"))
    config = IsaacLauncherConfig(source_root=workspace,
        remote=remote, simulator_host="isaac-host",
        static_peers=("isaac-host", "runtime-host"), state_root=tmp_path / "outer-state",
        instance_id="isaac-fixture", ssh_executable=ssh)
    # Docker returns the exact digest forwarded by the production shell.
    outer = IsaacLauncher(config)
    status = outer._remote_container_operation("status")
    assert status["state"] == "degraded"
    assert status["container_running"] is False
    assert status["owned_resources"][0]["container_id"] == "d" * 64
    assert status["resource_observations"][0]["presence"] == "present"


@pytest.mark.parametrize("flag", [(), ("--keep-evidence",)])
def test_mounted_stop_captures_only_bounded_tail_and_summary(tmp_path, flag):
    root = tmp_path / "durable"
    root.mkdir()
    journal = root / "journal.sqlite3"
    journal.write_bytes(b"durable evidence")
    completed, environment = _run_launcher(tmp_path, "stop", *flag,
        FAKE_ACTUAL_STATE_ROOT=str(root), FAKE_LOG_BYTES="10000043")
    assert completed.returncode == 0, completed.stderr
    evidence = next((root / "evidence").iterdir())
    tail = (evidence / "docker.log").read_bytes()
    assert len(tail) == 10000000 and tail.endswith(b"END")
    summary = json.loads((evidence / "docker-inspect.json").read_text())
    assert summary["container_id"] == "d"*64 and summary["manyforge_export_kind"] == "console_tail"
    assert journal.read_bytes() == b"durable evidence"
    assert not (evidence / "manyforge-state").exists()
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text()
    assert "cp " not in calls and "rm " in calls


def test_plain_stop_stops_before_failed_capture_and_keeps_container(tmp_path):
    root = tmp_path / "durable"
    completed, environment = _run_launcher(tmp_path, "stop", FAKE_ACTUAL_STATE_ROOT=str(root), FAKE_LOGS_FAIL="true")
    assert completed.returncode == 69
    assert Path(environment["FAKE_DOCKER_STOPPED"]).exists()
    assert not Path(environment["FAKE_DOCKER_REMOVED"]).exists()
    receipt = json.loads(next((root / "evidence").glob("*.partial/docker-inspect.json")).read_text())
    assert receipt["container_id"] == "d"*64
    assert "capture failed, container retained" in completed.stderr


def test_failed_developer_start_uses_same_capture_path(tmp_path):
    launcher = _copy_writable_launcher(tmp_path)
    root = tmp_path / "cache/runtime/manyforge-development-workbench"
    environment = _fake_docker_environment(tmp_path, FAKE_WORKSPACE=str(launcher.parents[1]), FAKE_CONTAINER_PRESENT="false", FAKE_EXIT_AFTER_RUN="true",
        MANYFORGE_DEV_IMAGE="sha256:"+"e"*64, FAKE_ACTUAL_STATE_ROOT=str(root))
    completed = subprocess.run(["bash", str(launcher), "start"], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False)
    assert completed.returncode == 69
    assert Path(environment["FAKE_DOCKER_STOPPED"]).exists()
    assert Path(environment["FAKE_DOCKER_REMOVED"]).exists()
    assert list((root / "evidence").glob("*/docker.log"))
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text()
    assert "cp " not in calls
    # The console tail printed for the failed start carries Docker's times.
    assert "logs --timestamps --tail 200 " + "d" * 64 + "\n" in calls


def test_legacy_transition_refuses_nonempty_target_before_removal(tmp_path):
    root = tmp_path / "target"
    root.mkdir()
    (root / "journal.sqlite3").write_bytes(b"unrelated existing state")
    completed, environment = _run_launcher(tmp_path, "start", FAKE_INITIAL_EXITED="true",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(root), FAKE_ACTUAL_STATE_ROOT="")
    assert completed.returncode == 69 and "legacy unmounted transition" in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text()
    assert "rm " not in calls and "run " not in calls and "cp " not in calls
    assert (root / "journal.sqlite3").read_bytes() == b"unrelated existing state"


def _older_receipt(tmp_path, *, mounted=True, receipt=True, root=None):
    identity = "a"*64
    root = root or tmp_path / "older-root"
    evidence = root / "evidence" if mounted else tmp_path / "cache/evidence"
    mounts = [{"Type":"bind","Source":str(REPOSITORY_ROOT),"Destination":"/workspace"}]
    if mounted:
        mounts.insert(0, {"Type":"bind","Source":str(root),"Destination":"/tmp/manyforge-state"})
    if receipt:
        partial = evidence / "20261013T000000Z.partial"
        partial.mkdir(parents=True)
        (partial / "docker-inspect.json").write_text(json.dumps({"container_id":identity,"image":"sha256:test","mounts":mounts,"state":{"running":False}}))
    return {"FAKE_OLDER_ID":identity,"FAKE_OLDER_STATE_ROOT":str(root) if mounted else "",
        "FAKE_OLDER_ROW":json.dumps({"Id":identity,"Image":"sha256:test","Mounts":mounts,"State":{"Running":False}})}


@pytest.mark.parametrize("older_failure", [False, True])
def test_failed_capture_retries_receipt_matched_older_once_then_removes(tmp_path, older_failure):
    settings = _older_receipt(tmp_path)
    completed, environment = _run_launcher(tmp_path, "stop", FAKE_ACTUAL_STATE_ROOT=str(tmp_path / "current-root"),
        FAKE_LOGS_FAIL="true", FAKE_OLDER_LOGS_FAIL=str(older_failure).lower(), **settings)
    assert completed.returncode == 69
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert calls.count("logs --timestamps "+"a"*64) == 1
    assert "rm "+"a"*64 in calls
    assert not any(c.startswith("rm ") and c != "rm "+"a"*64 for c in calls)
    assert "persistent state remains" in completed.stderr if older_failure else "capture succeeded" in completed.stderr


@pytest.mark.parametrize("case", ["historical", "legacy"])
def test_retained_cap_keeps_unknown_and_failed_legacy_exceptions(tmp_path, case):
    settings = _older_receipt(tmp_path, mounted=case=="historical", receipt=case!="historical")
    completed, environment = _run_launcher(tmp_path, "stop", FAKE_ACTUAL_STATE_ROOT=str(tmp_path / "current-root"),
        FAKE_LOGS_FAIL="true", FAKE_OLDER_LOGS_FAIL="true", **settings)
    assert completed.returncode == 69
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert "rm "+"a"*64 not in calls
    assert "manually export" in completed.stderr
    assert "unidentified stopped" in completed.stderr if case=="historical" else "its only console trace" in completed.stderr


def test_older_default_root_retry_uses_aggregate_accounting_from_actual_mount(tmp_path):
    older_root = tmp_path / "cache/runtime/older-workbench"
    current_root = tmp_path / "cache/runtime/manyforge-development-workbench"
    settings = _older_receipt(tmp_path, root=older_root)
    (current_root / "execution-state").mkdir(parents=True)
    for stamp in ("20261010T000000Z", "20261011T000000Z"):
        capture = current_root / "evidence" / stamp
        capture.mkdir(parents=True)
        (capture / "docker.log").write_bytes(b"other root's closed trace")
        (capture / "docker-inspect.json").write_text(json.dumps({
            "container_id":"c"*64,"image":"sha256:"+"e"*64,"manyforge_export_kind":"console_tail",
            "state":{"running":False},"mounts":[{"Type":"bind","Source":str(current_root),"Destination":"/tmp/manyforge-state"},
                {"Type":"bind","Source":str(REPOSITORY_ROOT),"Destination":"/workspace"}]}))
    site = tmp_path / "manyforge.site.json"
    site.write_text(json.dumps({"schema": "manyforge.site.v2", "disk_always_free_bytes": 2**53 - 1}))
    completed, environment = _run_launcher(tmp_path, "stop", FAKE_ACTUAL_STATE_ROOT=str(current_root),
        FAKE_LOGS_FAIL="true", FAKE_OLDER_LOGS_FAIL="false",
        MANYFORGE_DEV_SITE_SETTINGS=str(site), **settings)
    assert completed.returncode == 69
    assert "capture succeeded" in completed.stderr
    assert "default-root aggregate log/evidence pressure" in completed.stderr
    assert "configured-root log/evidence pressure" not in completed.stderr
    assert "rm "+"a"*64 in Path(environment["FAKE_DOCKER_CALLS"]).read_text()
    assert list((current_root / "evidence").glob("*.partial"))
    assert (current_root / "evidence/20261010T000000Z/docker.log").read_bytes()==b"other root's closed trace"
    assert (current_root / "evidence/20261011T000000Z/docker.log").read_bytes()==b"other root's closed trace"


@pytest.mark.parametrize("status", ["paused", "restarting"])
def test_nonrunning_active_root_users_refuse_start_and_rotation(tmp_path,status):
    root=tmp_path/"cache/runtime/manyforge-development-workbench"
    root.mkdir(parents=True)
    (root/"protected-artifact").write_bytes(b"active root")
    completed,environment=_run_launcher(tmp_path,"start",FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_IMAGE="sha256:"+"e"*64,FAKE_BOUND_STATE_ROOT=str(root),FAKE_BOUND_STATUS=status)
    assert completed.returncode==69 and "overlapping live ManyForge state root" in completed.stderr
    assert "run -d " not in Path(environment["FAKE_DOCKER_CALLS"]).read_text()
    assert (root/"protected-artifact").read_bytes()==b"active root"
    calls=Path(environment["FAKE_DOCKER_CALLS"]).read_text()
    assert "status=paused" in calls and "status=restarting" in calls


@pytest.mark.parametrize("mounted", [False,True])
def test_symlinked_cache_ancestor_can_capture_stop(tmp_path,mounted):
    actual=tmp_path/"actual-storage"
    actual.mkdir()
    alias=tmp_path/"ssd-alias"
    alias.symlink_to(actual,target_is_directory=True)
    root=alias/"cache/runtime/manyforge-development-workbench"
    root.mkdir(parents=True)
    settings={"FAKE_ACTUAL_STATE_ROOT":str(root) if mounted else ""}
    completed,environment=_run_launcher(tmp_path,"stop",MANYFORGE_DEV_CACHE_BASE=str(alias/"cache"),**settings)
    if not mounted:
        # A stopped container without its state mount is refused and kept.
        assert completed.returncode==69
        assert "Cannot capture stopped container without its /tmp/manyforge-state mount." in completed.stderr
        assert "Container is stopped and retained" in completed.stderr
        assert Path(environment["FAKE_DOCKER_STOPPED"]).exists()
        assert not Path(environment["FAKE_DOCKER_REMOVED"]).exists()
        calls=Path(environment["FAKE_DOCKER_CALLS"]).read_text()
        assert "logs " not in calls and "rm " not in calls
        return
    assert completed.returncode==0,completed.stderr
    assert Path(environment["FAKE_DOCKER_REMOVED"]).exists()
    evidence=actual/"cache/runtime/manyforge-development-workbench/evidence"
    assert list(evidence.glob("*/docker.log"))


def test_mounted_symlinked_evidence_descendant_stops_but_refuses_capture(tmp_path):
    root=tmp_path/"runtime"
    root.mkdir()
    outside=tmp_path/"foreign"
    outside.mkdir()
    (root/"evidence").symlink_to(outside,target_is_directory=True)
    completed,environment=_run_launcher(tmp_path,"stop",FAKE_ACTUAL_STATE_ROOT=str(root))
    assert completed.returncode==69
    assert "Container is stopped, capture failed, container retained" in completed.stderr
    assert Path(environment["FAKE_DOCKER_STOPPED"]).exists()
    assert not Path(environment["FAKE_DOCKER_REMOVED"]).exists()
    assert not list(outside.iterdir())


def test_symlinked_cache_ancestor_can_start_new_workbench(tmp_path):
    launcher = _copy_writable_launcher(tmp_path)
    actual=tmp_path/"actual-storage"
    actual.mkdir()
    alias=tmp_path/"ssd-alias"
    alias.symlink_to(actual,target_is_directory=True)
    environment=_fake_docker_environment(tmp_path,FAKE_WORKSPACE=str(launcher.parents[1]),FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_CACHE_BASE=str(alias/"cache"),MANYFORGE_DEV_IMAGE="sha256:"+"e"*64)
    completed=subprocess.run(["bash",str(launcher),"start"],cwd=REPOSITORY_ROOT,
        env=environment,capture_output=True,text=True,check=False)
    assert completed.returncode==0,completed.stderr
    assert (actual/"cache/runtime/manyforge-development-workbench").is_dir()
    assert "run " in Path(environment["FAKE_DOCKER_CALLS"]).read_text()


def test_repeated_mounted_log_failures_reuse_one_partial_and_keep_previous_tail(tmp_path):
    root = tmp_path/'durable'
    environment = _fake_docker_environment(tmp_path, FAKE_ACTUAL_STATE_ROOT=str(root), FAKE_LOGS_FAIL='true')
    partial = None
    for attempt in range(3):
        completed = subprocess.run(['/bin/bash', str(LAUNCHER), 'stop'], cwd=REPOSITORY_ROOT,
            env=environment, capture_output=True, text=True, check=False)
        assert completed.returncode == 69, completed.stderr
        assert Path(environment['FAKE_DOCKER_STOPPED']).exists()
        assert not Path(environment['FAKE_DOCKER_REMOVED']).exists()
        partials = list((root/'evidence').glob('*.partial'))
        assert len(partials) == 1 and partials[0].name == '.mounted-'+'d'*64+'.partial'
        partial = partials[0]
        if attempt == 0:
            (partial/'docker.log').write_bytes(b'previous successful bounded tail')
        else:
            assert (partial/'docker.log').read_bytes() == b'previous successful bounded tail'
    environment['FAKE_LOGS_FAIL'] = 'false'
    completed = subprocess.run(['/bin/bash', str(LAUNCHER), 'stop'], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    assert not partial.exists() and not list((root/'evidence').glob('*.partial'))
    evidence = next((root/'evidence').iterdir())
    assert (evidence/'docker.log').read_bytes() == b'preserved log\n'
    assert not (evidence/'.docker.log.next').exists()
    assert Path(environment['FAKE_DOCKER_REMOVED']).exists()



@pytest.mark.parametrize('user_file', [False, True])
def test_start_completes_mounted_stopped_predecessor_capture_and_preserves_durable_root(tmp_path, user_file):
    launcher = _copy_writable_launcher(tmp_path)
    root = tmp_path/'cache/runtime/manyforge-development-workbench'
    environment = _fake_docker_environment(tmp_path, FAKE_WORKSPACE=str(launcher.parents[1]),
        FAKE_ACTUAL_STATE_ROOT=str(root),
        FAKE_INITIAL_EXITED='true', MANYFORGE_DEV_IMAGE='sha256:test')
    docker = tmp_path/'bin/docker'
    fake = docker.read_text().replace('|| ${FAKE_INITIAL_EXITED:-false} == true',
        '|| ( ${FAKE_INITIAL_EXITED:-false} == true && ! -e "$FAKE_DOCKER_STARTED" )')
    fake = fake.replace('    : > "$FAKE_DOCKER_STARTED"',
        '    rm -f -- "$FAKE_DOCKER_STOPPED"\n    : > "$FAKE_DOCKER_STARTED"')
    docker.write_text(fake)
    # The predecessor's owner data in its session folder (the pre-session
    # root layout is no longer migrated, OD-276).
    durable = root/'current/execution-state/operation-journal.sqlite3'
    durable.parent.mkdir(parents=True)
    durable.write_bytes(b'owner journal')
    before = durable.read_bytes()
    partial = root/'evidence'/('.mounted-'+'d'*64+'.partial')
    partial.mkdir(parents=True)
    mounts = [{'Type':'bind','Source':str(root),'Destination':'/tmp/manyforge-state'},
        {'Type':'bind','Source':environment['FAKE_WORKSPACE'],'Destination':'/workspace'}]
    (partial/'docker-inspect.json').write_text(json.dumps({'container_id':'d'*64,
        'image':'sha256:test','mounts':mounts,'state':{'running':False},'manyforge_export_kind':'console_tail'}))
    (partial/'docker.log').write_bytes(b'previous partial tail')
    if user_file:
        (partial/'operator-note.txt').write_bytes(b'useful user evidence')
    completed = subprocess.run(['/bin/bash', str(launcher), 'start'], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    calls = Path(environment['FAKE_DOCKER_CALLS']).read_text().splitlines()
    position = lambda command: next(index for index, call in enumerate(calls) if call.startswith(command+' '))
    build_pos = next(index for index, call in enumerate(calls) if call.startswith('run --rm ') and 'dev-workbench.py build' in call)
    assert position('stop') < position('logs') < position('rm') < build_pos < position('run -d')
    archived = list((root / "previous-runs").iterdir())
    assert len(archived) == 1
    archived_durable = archived[0] / "execution-state/operation-journal.sqlite3"
    assert archived_durable.read_bytes() == before and not partial.exists()
    assert not durable.exists()
    assert {p.name for p in (root / "current").iterdir()} == {"session.json", "ros-discovery"}
    captured = next(p for p in (root/'evidence').iterdir() if not p.name.endswith('.partial'))
    assert (captured/'docker.log').read_bytes() == b'preserved log\n'
    assert {p.name for p in captured.iterdir()} == {'docker-inspect.json', 'docker.log'}
    assert json.loads((captured/'docker-inspect.json').read_text())['container_id'] == 'd'*64
    assert f'-v {root}:/tmp/manyforge-state' in calls[position('run -d')]


def test_owned_extra_entries_removed_in_place_without_adding_failed_capture_siblings(tmp_path):
    root = tmp_path/'durable'
    environment = _fake_docker_environment(tmp_path, FAKE_ACTUAL_STATE_ROOT=str(root), FAKE_LOGS_FAIL='true')
    partial = root/'evidence'/('.mounted-'+'d'*64+'.partial')
    partial.mkdir(parents=True)
    mounts = [{'Type':'bind','Source':str(root),'Destination':'/tmp/manyforge-state'},
        {'Type':'bind','Source':str(REPOSITORY_ROOT),'Destination':'/workspace'}]
    (partial/'docker-inspect.json').write_text(json.dumps({'container_id':'d'*64,
        'image':'sha256:test','mounts':mounts,'state':{'running':False},'manyforge_export_kind':'console_tail'}))
    (partial/'docker.log').write_bytes(b'previous partial tail')
    (partial/'operator-note.txt').write_bytes(b'user evidence')
    (partial/'user-directory').mkdir()
    (partial/'user-directory/note').write_bytes(b'user evidence')
    outside = tmp_path/'outside'
    outside.write_bytes(b'foreign target')
    (partial/'user-link').symlink_to(outside)
    for _ in range(3):
        completed = subprocess.run(['/bin/bash', str(LAUNCHER), 'stop'], cwd=REPOSITORY_ROOT,
            env=environment, capture_output=True, text=True, check=False)
        assert completed.returncode == 69, completed.stderr
        assert not Path(environment['FAKE_DOCKER_REMOVED']).exists()
        assert list((root/'evidence').glob('*.partial')) == [partial]
        assert (partial/'docker.log').read_bytes() == b'previous partial tail'
        assert {p.name for p in partial.iterdir()} <= {'docker-inspect.json', 'docker.log', '.docker.log.next'}
        assert outside.read_bytes() == b'foreign target'
    environment['FAKE_LOGS_FAIL'] = 'false'
    completed = subprocess.run(['/bin/bash', str(LAUNCHER), 'stop'], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    assert not list((root/'evidence').glob('*.partial'))
    assert Path(environment['FAKE_DOCKER_REMOVED']).exists()
    assert outside.read_bytes() == b'foreign target'


def test_start_creates_owner_only_writable_runtime_under_group_umask(tmp_path: Path) -> None:
    environment = _fake_docker_environment(tmp_path, MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false")
    completed = subprocess.run(["bash", "-c", 'umask 0002; exec bash "$0" start', str(LAUNCHER)],
        cwd=REPOSITORY_ROOT, env=environment, capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    runtime_root = tmp_path / "cache/runtime/manyforge-development-workbench"
    for directory in (runtime_root, runtime_root / "current"):
        assert directory.stat().st_mode & 0o022 == 0, directory


def test_build_prepares_sources_then_builds_the_default_full_ros_image(tmp_path: Path) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    workspace = launcher.parents[1]
    calls = tmp_path / "calls"
    setup = launcher.parent / "setup-docker.sh"
    setup.write_text(f'#!/usr/bin/env bash\nprintf "setup %s\\n" "$*" >> {calls}\n')
    setup.chmod(0o755)
    fake_bin = tmp_path / "bin"
    fake_bin.mkdir()
    docker = fake_bin / "docker"
    docker.write_text(f'#!/usr/bin/env bash\nprintf "docker %s image=%s suite=%s\\n" "$*" '
                      f'"$MANYFORGE_ROS_FULL_IMAGE" "$NVIDIA_ISAAC_ROS_RELEASE_SUITE" >> {calls}\n')
    docker.chmod(0o755)
    environment = {key: value for key, value in os.environ.items()
                   if key not in ("MANYFORGE_DEV_IMAGE", "MANYFORGE_ROS_FULL_IMAGE",
                                  "NVIDIA_ISAAC_ROS_RELEASE_SUITE")}
    environment["PATH"] = f"{fake_bin}:{environment['PATH']}"
    completed = subprocess.run(["bash", str(launcher), "build"], cwd=tmp_path, env=environment,
        capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    suite = "noble-jetpack" if Path("/etc/nv_tegra_release").exists() else "noble"
    assert calls.read_text().splitlines() == [
        "setup --prepare-only",
        f"docker compose -f {workspace}/docker-compose.yaml --profile ros-full build ros-jazzy-full "
        f"image=manyforge-ros-lyrical-full suite={suite}",
        f"docker build --file {workspace}/manyforge_handeye/Dockerfile "
        "--build-arg MANYFORGE_ROS_IMAGE=manyforge-ros-lyrical-full "
        f"--tag manyforge-handeye:{(workspace / 'VERSION').read_text().strip()} {workspace} image= suite=",
    ]
    assert "compose-dev.sh start" in completed.stdout



@pytest.mark.parametrize("argument, reference", [
    (None, "ghcr.io/pastoriomarco/manyforge-ros:9.8.7"),
    ("registry.example/ros:custom", "registry.example/ros:custom"),
    ("sha256:" + "a" * 64, "ghcr.io/pastoriomarco/manyforge-ros@sha256:" + "a" * 64),
])
def test_pull_tags_the_published_image_as_the_image_start_runs(
    tmp_path: Path, argument: str | None, reference: str
) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    (launcher.parents[1] / "VERSION").write_text("9.8.7\n")
    calls = tmp_path / "calls"
    fake_bin = tmp_path / "bin"
    fake_bin.mkdir()
    docker = fake_bin / "docker"
    docker.write_text(f'#!/usr/bin/env bash\nprintf "docker %s\\n" "$*" >> {calls}\n')
    docker.chmod(0o755)
    environment = {key: value for key, value in os.environ.items()
                   if key not in ("MANYFORGE_DEV_IMAGE", "MANYFORGE_ROS_FULL_IMAGE")}
    environment["PATH"] = f"{fake_bin}:{environment['PATH']}"
    arguments = ["pull"] if argument is None else ["pull", argument]
    completed = subprocess.run(["bash", str(launcher), *arguments], cwd=tmp_path,
        env=environment, capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    assert calls.read_text().splitlines() == [
        f"docker pull {reference}",
        f"docker image tag {reference} manyforge-ros-lyrical-full",
    ]
    assert "compose-dev.sh start" in completed.stdout


def test_pull_refuses_extra_arguments(tmp_path: Path) -> None:
    completed, environment = _run_launcher(tmp_path, "pull", "one", "two")
    assert completed.returncode == 64
    assert not Path(environment["FAKE_DOCKER_CALLS"]).exists()

def test_start_native_build_failure_exits_before_session_or_serve_container(tmp_path: Path) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    root = tmp_path / "runtime"
    environment = _fake_docker_environment(tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]), MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false", MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(root),
        FAKE_NATIVE_BUILD_FAIL="true")
    completed = subprocess.run(["bash", str(launcher), "start"], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False)
    assert completed.returncode == 69
    # Build output streams to the start log; stdout stays for the start result.
    assert "native build output" in completed.stderr
    assert "Native build failed" in completed.stderr
    assert completed.stdout == ""
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert any(call.startswith("run --rm ") for call in calls)
    assert not any(call.startswith("run -d ") for call in calls)
    assert not (root / "current").exists()


@pytest.mark.parametrize("fails", [False, True])
def test_build_native_runs_only_the_start_build_step(tmp_path: Path, fails: bool) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    environment = _fake_docker_environment(tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]), MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false", FAKE_NATIVE_BUILD_FAIL=str(fails).lower(),
        MANYFORGE_ROS_DEPENDENCY_SETUP_SCRIPTS="/qualified/setup.bash")
    completed = subprocess.run(["bash", str(launcher), "build-native"], cwd=REPOSITORY_ROOT,
        env=environment, capture_output=True, text=True, check=False)
    assert "native build output" in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    runs = [call for call in calls if call.startswith("run ")]
    assert len(runs) == 1 and runs[0].startswith("run --rm ")
    assert runs[0].endswith("sha256:test python3 scripts/dev-workbench.py build")
    for shared in (f"--user {os.getuid()}:{os.getgid()}", "--env HOME=/runner/home",
                   f"-v {launcher.parents[1]}:/workspace",
                   f"-v {tmp_path / 'cache/images/test'}:/runner",
                   "--env MANYFORGE_ROS_DEPENDENCY_SETUP_SCRIPTS"):
        assert shared in runs[0]
    assert not (tmp_path / "cache/runtime").exists()
    if fails:
        assert completed.returncode == 69
        assert "Native build failed" in completed.stderr
        assert completed.stdout == ""
    else:
        assert completed.returncode == 0, completed.stderr
        assert completed.stdout == "Native build complete.\n"


@pytest.mark.parametrize("argument,reference,absent", [
    (None, "ghcr.io/pastoriomarco/manyforge:9.8.7", False),
    (None, "ghcr.io/pastoriomarco/manyforge:9.8.7", True),
    ("sha256:" + "a" * 64, "ghcr.io/pastoriomarco/manyforge@sha256:" + "a" * 64, False),
])
def test_run_starts_the_prebuilt_image_as_operator_mode_without_building(
    tmp_path: Path, argument: str | None, reference: str, absent: bool
) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    (launcher.parents[1] / "VERSION").write_text("9.8.7\n")
    environment = _fake_docker_environment(tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]), MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false", FAKE_IMAGE_ABSENT=str(absent).lower(),
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"), ROS_DOMAIN_ID="7")
    arguments = ["run"] if argument is None else ["run", argument]
    completed = subprocess.run(["bash", str(launcher), *arguments], cwd=tmp_path,
        env=environment, capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    assert "ManyForge 9.8.7: starting (" + reference + ")" in completed.stdout
    assert "ManyForge is ready in " in completed.stdout
    assert "s: http://localhost:9000" in completed.stdout
    # The status row stays in `status`; `run` prints only the phases.
    assert '"ready"' not in completed.stdout
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    # One image inspection reads the ID (OD-470 (z), startup A8).
    assert calls[0] == f"image inspect -f {{{{.Id}}}} {reference}"
    assert calls.count(f"image inspect -f {{{{.Id}}}} {reference}") == (2 if absent else 1)
    assert "image inspect manyforge-handeye:9.8.7" in calls
    assert "pull ghcr.io/pastoriomarco/manyforge-handeye:9.8.7" not in calls
    assert (f"pull {reference}" in calls) == absent
    # Nothing is built: the image holds the programs and the built GUI.
    assert not any(call.startswith("run --rm ") and "dev-workbench.py build" in call for call in calls)
    serve = next(call for call in calls if call.startswith("run -d "))
    cache = tmp_path / "cache/images/test"
    for part in ("--label manyforge.product=true", "--network host",
                 f"--user {os.getuid()}:{os.getgid()}", "--env HOME=/runner/home",
                 f"-v {cache / 'home'}:/runner/home",
                 f"-v {cache / 'repository-bootstrap-package'}:/runner/repository-bootstrap-package",
                 f"-v {tmp_path / 'runtime'}:/tmp/manyforge-state", "--env ROS_DOMAIN_ID"):
        assert part in serve, part
    for absent_part in (":/workspace", "MANYFORGE_BUILD_DIR", "node_modules"):
        assert absent_part not in serve, absent_part
    assert serve.endswith(
        "sha256:test python3 scripts/dev-workbench.py serve --composer-port 9000 "
        "--composer-bind-host 0.0.0.0 "
        "--composer-static-dir /workspace/manyforge_composer/frontend/dist")
    # Readiness is the operator mode's: every owner, Composer on 9000.
    assert any("status --operator-runtime --composer-port 9000" in call for call in calls)


@pytest.mark.parametrize("pull_fails", [False, True])
def test_run_provisions_missing_handeye_image_without_blocking_start(
    tmp_path: Path, pull_fails: bool
) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    workspace = launcher.parents[1]
    (workspace / "VERSION").write_text("9.8.7\n")
    environment = _fake_docker_environment(
        tmp_path, FAKE_WORKSPACE=str(workspace), MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false", FAKE_HANDEYE_IMAGE_ABSENT="true",
        FAKE_HANDEYE_PULL_FAIL=str(pull_fails).lower(), FAKE_PRODUCT_IMAGE_VERSION="9.8.8",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"),
    )
    completed = subprocess.run(
        ["bash", str(launcher), "run", "registry.example/manyforge:9.8.8"], cwd=tmp_path, env=environment,
        capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 0, completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    starter = next(i for i, call in enumerate(calls) if "-m manyforge_container_starter " in call)
    # The starter builds nothing: it bypasses the image's build-root entrypoint, so a
    # host user other than the image's build user can start it.
    assert "--entrypoint python3 " in calls[starter]
    setup = [
        "image inspect manyforge-handeye:9.8.8",
        "pull ghcr.io/pastoriomarco/manyforge-handeye:9.8.8",
    ]
    if not pull_fails:
        setup.append("image tag ghcr.io/pastoriomarco/manyforge-handeye:9.8.8 manyforge-handeye:9.8.8")
    assert calls[starter - len(setup):starter] == setup
    assert ("Hand-eye calibration image is unavailable" in completed.stderr) == pull_fails
    assert not any(call.startswith("build ") for call in calls)


def test_run_refuses_extra_arguments(tmp_path: Path) -> None:
    completed, environment = _run_launcher(tmp_path, "run", "one", "two")
    assert completed.returncode == 64
    assert not Path(environment["FAKE_DOCKER_CALLS"]).exists()


@pytest.mark.parametrize("command,running,message", [
    # Different names: the product's `manyforge`, the development default.
    ("run", "manyforge-development-workbench false", "A development workbench is running"),
    # A workbench started before the manyforge.product label is development.
    ("run", "isolated-workbench ", "A development workbench is running"),
    ("start", "manyforge true", "ManyForge is running (container manyforge)"),
    # Same name: the product container under the development default name.
    ("start", "manyforge-development-workbench true", "ManyForge is running"),
])
def test_run_and_start_refuse_a_running_workbench_of_the_other_kind(
    tmp_path: Path, command: str, running: str, message: str
) -> None:
    completed, environment = _run_launcher(
        tmp_path, command, MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_RUNNING_WORKBENCHES=running)
    assert completed.returncode == 69
    assert message in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    # Refused before the own-name container is touched or anything starts.
    assert not any(call.startswith(("run ", "stop ", "rm ", "inspect ")) for call in calls)


def test_start_ignores_a_running_workbench_of_the_same_kind_under_another_name(
    tmp_path: Path,
) -> None:
    completed, _ = _run_launcher(
        tmp_path, "start", MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"),
        FAKE_RUNNING_WORKBENCHES="isolated-workbench false")
    assert completed.returncode == 0, completed.stderr


def test_status_of_the_prebuilt_image_reads_every_owner_on_9000(tmp_path: Path) -> None:
    completed, environment = _run_launcher(
        tmp_path, "status", MANYFORGE_DEV_IMAGE="sha256:test", FAKE_PRODUCT_LABEL="true")
    assert completed.returncode == 0, completed.stderr
    assert json.loads(completed.stdout)["workbench"] == {"ready": True}
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text()
    assert "status --operator-runtime --composer-port 9000" in calls


@pytest.mark.parametrize("project", [
    "examples/mock_lite6_pick_and_place.scenario",
    "/home/user/Projects/cell.scenario",
])
def test_run_loads_a_project_like_start_and_waits_for_it(tmp_path: Path, project: str) -> None:
    completed, environment = _run_launcher(
        tmp_path, "run", "--project", project, "sha256:" + "a" * 64,
        MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"))
    assert completed.returncode == 0, completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert calls[0] == "image inspect -f {{.Id}} ghcr.io/pastoriomarco/manyforge@sha256:" + "a" * 64
    # The same serve option start passes; the container maps a host path under
    # a project folder (dev-workbench.py), and ready requires that Scenario.
    serve = next(call for call in calls if call.startswith("run -d "))
    assert serve.endswith(
        "--composer-static-dir /workspace/manyforge_composer/frontend/dist --project " + project)
    assert any(call.endswith("status --operator-runtime --composer-port 9000 --project " + project)
               for call in calls)


@pytest.mark.parametrize("arguments", [
    ("--bootstrap-project", "examples/x.scenario"),
    ("--project",),
    ("--project", "examples/x.scenario", "one", "two"),
])
def test_run_refuses_options_start_alone_takes(tmp_path: Path, arguments: tuple[str, ...]) -> None:
    completed, environment = _run_launcher(tmp_path, "run", *arguments)
    assert completed.returncode == 64
    assert not Path(environment["FAKE_DOCKER_CALLS"]).exists()


def test_logs_reads_the_workbench_container(tmp_path: Path) -> None:
    completed, environment = _run_launcher(
        tmp_path, "logs", "--tail", "5", MANYFORGE_DEV_CONTAINER_NAME="named-workbench")
    assert completed.returncode == 0, completed.stderr
    assert completed.stdout == "preserved log\n"
    assert Path(environment["FAKE_DOCKER_CALLS"]).read_text() == "logs --tail 5 named-workbench\n"


WRAPPER = REPOSITORY_ROOT / "manyforge"


def _launcher_kit(tmp_path: Path) -> Path:
    """The kit Dockerfile.manyforge ships: ./manyforge beside scripts/compose-dev.sh."""

    launcher = _copy_writable_launcher(tmp_path)
    (launcher.parents[1] / "VERSION").write_text("9.8.7\n")
    wrapper = launcher.parents[1] / "manyforge"
    wrapper.write_text(WRAPPER.read_text(encoding="utf-8"), encoding="utf-8")
    wrapper.chmod(0o755)
    launcher.chmod(0o755)
    return wrapper


def test_wrapper_maps_product_names_onto_the_launcher_settings(tmp_path: Path) -> None:
    wrapper = _launcher_kit(tmp_path)
    folder = tmp_path / "Projects"
    folder.mkdir()
    site = tmp_path / "site" / "manyforge.site.json"
    site.parent.mkdir()
    site.write_text(json.dumps({"schema": "manyforge.site.v2", "project_folders": [str(folder)]}))
    environment = _fake_docker_environment(
        tmp_path, FAKE_WORKSPACE=str(wrapper.parent), MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_SITE_SETTINGS=str(site),
        MANYFORGE_DATA_DIR=str(tmp_path / "data"),
        MANYFORGE_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"),
        MANYFORGE_CONTAINER_NAME="manyforge-product",
        MANYFORGE_START_TIMEOUT_SECONDS="5",
        # The launcher's own names are not read through the wrapper.
        MANYFORGE_DEV_CONTAINER_NAME="ignored-name",
        MANYFORGE_DEV_START_TIMEOUT_SECONDS="0")
    completed = subprocess.run([str(wrapper), "run", "--project", str(folder / "cell.scenario")],
        cwd=tmp_path, env=environment, capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    assert "s: http://localhost:9000" in completed.stdout
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert calls[0] == "image inspect -f {{.Id}} ghcr.io/pastoriomarco/manyforge:9.8.7"
    serve = next(call for call in calls if call.startswith("run -d "))
    data = tmp_path / "data/images/test"
    for part in ("--name manyforge-product", "--label manyforge.product=true",
                 f"-v {site.parent}:{site.parent}:ro", f"--site-settings {site}",
                 f"-v {folder}:/projects/Projects",
                 f"-v {data / 'home'}:/runner/home",
                 f"-v {tmp_path / 'runtime'}:/tmp/manyforge-state",
                 f"-v {tmp_path / 'data/state/composer'}:/var/lib/manyforge/composer",
                 f"--project {folder / 'cell.scenario'}"):
        assert part in serve, part
    assert "ignored-name" not in "\n".join(calls)


def test_wrapper_without_product_names_uses_the_product_defaults(tmp_path: Path) -> None:
    wrapper = _launcher_kit(tmp_path)
    environment = _fake_docker_environment(
        tmp_path, FAKE_WORKSPACE=str(wrapper.parent), MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_SITE_SETTINGS=str(tmp_path / "ignored.json"))
    completed = subprocess.run([str(wrapper), "run"], cwd=tmp_path, env=environment,
        capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    serve = next(call for call in Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
                 if call.startswith("run -d "))
    # Product defaults: container `manyforge`, data under .manyforge/ in the
    # launcher folder (compose-dev.sh alone keeps its development defaults).
    data = wrapper.parent / ".manyforge"
    assert "--name manyforge " in serve
    assert f"-v {data / 'images/test/home'}:/runner/home" in serve
    assert f"-v {data / 'runtime/manyforge'}:/tmp/manyforge-state" in serve
    assert f"-v {data / 'state/composer'}:/var/lib/manyforge/composer" in serve
    assert "--site-settings" not in serve and "ignored.json" not in serve


@pytest.mark.parametrize("arguments,expected", [
    (("status",), "exec {} python3 scripts/dev-workbench.py status --operator-runtime --composer-port 9000"),
    (("stop",), "stop --time 30 {}"),
    (("logs", "--follow"), "logs --follow {}"),
])
@pytest.mark.parametrize("name", [None, "manyforge-product"])
def test_wrapper_status_stop_and_logs_use_the_launcher(
    tmp_path: Path, arguments: tuple[str, ...], expected: str, name: str | None
) -> None:
    wrapper = _launcher_kit(tmp_path)
    environment = _fake_docker_environment(
        tmp_path, FAKE_WORKSPACE=str(wrapper.parent), MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_PRODUCT_LABEL="true", **({"MANYFORGE_CONTAINER_NAME": name} if name else {}))
    completed = subprocess.run([str(wrapper), *arguments], cwd=tmp_path, env=environment,
        capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    assert expected.format(name or "manyforge") in Path(
        environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()


@pytest.mark.parametrize("arguments", [("stop",), ("collect", "--list")])
def test_wrapper_helpers_use_the_image_the_container_runs(tmp_path: Path, arguments: tuple[str, ...]) -> None:
    """`run <reference>` started another image than VERSION's, which is not here."""
    wrapper = _launcher_kit(tmp_path)
    root = tmp_path / "state-root"
    root.mkdir()
    environment = _fake_docker_environment(
        tmp_path, FAKE_WORKSPACE=str(wrapper.parent), MANYFORGE_DEV_IMAGE="sha256:default",
        FAKE_CONTAINER_IMAGE="sha256:other", FAKE_HELPER_IMAGE_ABSENT="true", FAKE_PRODUCT_LABEL="true",
        FAKE_ACTUAL_STATE_ROOT=str(root), MANYFORGE_RUNTIME_STATE_ROOT=str(root))
    completed = subprocess.run([str(wrapper), *arguments], cwd=tmp_path, env=environment,
        capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    helpers = [call for call in Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
               if "scripts.lib.launcher_helper" in call]
    assert helpers and all(" sha256:other -m scripts.lib.launcher_helper" in call for call in helpers)


def test_wrapper_names_the_product_when_it_is_stopped(tmp_path: Path) -> None:
    wrapper = _launcher_kit(tmp_path)
    environment = _fake_docker_environment(
        tmp_path, FAKE_WORKSPACE=str(wrapper.parent), MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false")
    stopped = subprocess.run([str(wrapper), "stop"], cwd=tmp_path, env=environment,
        capture_output=True, text=True, check=False)
    assert stopped.returncode == 0, stopped.stderr
    assert stopped.stdout.strip() == "ManyForge is stopped."
    status = subprocess.run([str(wrapper), "status"], cwd=tmp_path, env=environment,
        capture_output=True, text=True, check=False)
    assert status.returncode == 69
    assert "ManyForge is stopped." in status.stderr
    assert "Development workbench" not in stopped.stdout + status.stderr


@pytest.mark.parametrize("arguments", [(), ("start",), ("build",), ("pull",)])
def test_wrapper_offers_only_the_product_commands(tmp_path: Path, arguments: tuple[str, ...]) -> None:
    wrapper = _launcher_kit(tmp_path)
    environment = _fake_docker_environment(tmp_path)
    completed = subprocess.run([str(wrapper), *arguments], cwd=tmp_path, env=environment,
        capture_output=True, text=True, check=False)
    assert completed.returncode == 64
    assert completed.stderr.startswith("Usage: ")
    assert not Path(environment["FAKE_DOCKER_CALLS"]).exists()


# OD-485 (a): the phases come as serve writes them to its output, which the
# launcher follows for the ready line; each is printed as it comes, in
# 0.4.2's wording, and nothing is replayed at ready.
def test_run_prints_each_start_up_phase_as_serve_writes_it(tmp_path: Path) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    (launcher.parents[1] / "VERSION").write_text("9.8.7\n")
    output = "\n".join((
        "starting Manager",
        '{"startup_phase":"manager"}',
        '{"startup_phase":"headless_api"}',
        '{"startup_phase":"program_runner"}',
        '{"startup_phase":"composer"}',
        '{"startup_phase":"scenario","scenario_id":"cell"}',
        "{", '  "ready": true,', '  "url": "http://localhost:9000"', "}",
    ))
    environment = _fake_docker_environment(tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]), MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false", FAKE_IMAGE_ABSENT="false",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"),
        FAKE_FOLLOW_OUTPUT=output, FAKE_EXEC_STATUS=json.dumps({"ready": True}))
    completed = subprocess.run(["bash", str(launcher), "run"], cwd=tmp_path,
        env=environment, capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    lines = completed.stdout.splitlines()
    start = lines.index("  container started")
    assert lines[start:start + 6] == [
        "  container started", "  Manager ready", "  Headless API ready",
        "  Program runner ready", "  Composer ready", "  Scenario cell loaded",
    ], completed.stdout + completed.stderr
    # Then the ready message; no phase is printed twice.
    assert lines[start + 6].startswith("ManyForge is ready in ")
    assert lines.count("  Manager ready") == 1


# A start (not the prebuilt image) does not print the phase lines.
def test_start_does_not_print_the_start_up_phases(tmp_path: Path) -> None:
    output = '{"startup_phase":"manager"}\n{\n  "ready": true,\n}'
    completed, _ = _run_launcher(
        tmp_path, "start", MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        FAKE_FOLLOW_OUTPUT=output, MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"))
    assert completed.returncode == 0, completed.stderr
    assert "Manager ready" not in completed.stdout


# OD-470 (z) W4: start waits for serve's ready line in the container's output
# (no 1 s polling), then reads the status once for its output. Startup A2:
# the serve container sets PYTHONPYCACHEPREFIX, so `docker exec` Python uses
# the bytecode under it.
def test_start_waits_for_the_ready_line_and_reads_the_status_once(tmp_path: Path) -> None:
    completed, environment = _run_launcher(
        tmp_path, "start", MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"))
    assert completed.returncode == 0, completed.stderr
    assert completed.stdout.endswith('{"ready":true}\nDevelopment workbench: http://localhost:3000\n')
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    serve = next(index for index, call in enumerate(calls) if call.startswith("run -d "))
    assert "-e PYTHONPYCACHEPREFIX=/tmp/manyforge-pycache" in calls[serve]
    # The session binds the container ID inside the running container (OD-542).
    assert calls[serve + 1].startswith("exec " + "d" * 64 + " python3 -m scripts.lib.launcher_helper bind-container ")
    assert calls[serve + 2:] == [
        "logs --follow " + "d" * 64,
        "exec " + "d" * 64 + " python3 -c import socket; socket.create_connection("
        '("127.0.0.1", 3000), timeout=0.5).close()',
        "exec " + "d" * 64 + " python3 scripts/dev-workbench.py status",
    ]


def test_removed_model_roots_names_replacement(tmp_path: Path) -> None:
    result, _ = _run_launcher(tmp_path, "start", MANYFORGE_DEV_MODEL_ROOTS="/old")
    assert result.returncode == 64
    assert "MANYFORGE_DEV_MODEL_ROOTS is no longer read: set model_folders" in result.stderr


@pytest.mark.parametrize("folders, reason", [
    (["relative"], "existing absolute directory"),
    (["/missing/model-folder"], "existing absolute directory"),
    (["/models", "/models"], "model_folders repeats"),
    ("invalid", "model_folders must be a list"),
])
def test_start_refuses_invalid_model_folders(tmp_path: Path, folders, reason: str) -> None:
    site = tmp_path / "site.json"
    site.write_text(json.dumps({"schema": "manyforge.site.v4", "model_folders": folders}))
    completed, env = _run_launcher(
        tmp_path, "start", MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_SITE_SETTINGS=str(site))
    assert completed.returncode == 64, completed.stderr
    assert reason in completed.stderr
    assert "run --detach " not in Path(env["FAKE_DOCKER_CALLS"]).read_text()


def test_starter_owns_docker_socket_and_stops_after_the_workbench(tmp_path: Path) -> None:
    runtime = tmp_path / "runtime"
    model_root = tmp_path / "models"
    model_root.mkdir()
    second = tmp_path / "other models"
    second.mkdir()
    site = tmp_path / "site.json"
    site.write_text(json.dumps({"schema": "manyforge.site.v4",
                                "model_folders": [str(model_root), str(second)]}))
    completed, environment = _run_launcher(
        tmp_path, "start", MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_SITE_SETTINGS=str(site), MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(runtime),
        FAKE_ACTUAL_STATE_ROOT=str(runtime))
    assert completed.returncode == 0, completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"])
    commands = calls.read_text().splitlines()
    starter = next(call for call in commands if call.startswith("run --detach "))
    workbench = next(call for call in commands if call.startswith("run -d "))
    assert "--network none" in starter
    assert "--security-opt no-new-privileges:true" in starter
    assert "--privileged" not in starter
    assert f"{tmp_path / 'docker.sock'}:/var/run/docker.sock" in starter
    assert f"--model-root {model_root} --model-root {second}" in starter
    assert starter.count("--model-root ") == 2
    assert "MANYFORGE_DEV_PROJECT_ROOTS" not in workbench
    assert f"--mesh-store {runtime}/current/artifacts/raw-artifacts/sha256" in starter
    # The socket path inside the starter is short and fixed, whatever the host cache path.
    assert ":/run/manyforge-container-starter " in starter
    assert "--socket /run/manyforge-container-starter/starter.sock " in starter
    assert "docker.sock" not in workbench
    assert "MANYFORGE_CONTAINER_STARTER_SOCKET=/run/manyforge-container-starter/starter.sock" in workbench
    assert commands.index(starter) < commands.index("logs --follow starter-instance") < commands.index(workbench)
    follower_pid = calls.with_name(calls.name + ".starter-follower-pid").read_text().strip()
    assert not Path(f"/proc/{follower_pid}").exists()

    stopped = subprocess.run(["bash", str(LAUNCHER), "stop"], cwd=REPOSITORY_ROOT,
                             env=environment, capture_output=True, text=True, check=False)
    assert stopped.returncode == 0, stopped.stderr
    stop_commands = [call for call in calls.read_text().splitlines() if call.startswith("stop ")]
    assert stop_commands == ["stop --time 30 manyforge-development-workbench",
                             "stop --time 15 starter-instance"]


def test_starter_failure_refuses_before_starting_the_workbench(tmp_path: Path) -> None:
    runtime = tmp_path / "runtime"
    completed, environment = _run_launcher(
        tmp_path, "start", MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        FAKE_STARTER_FAIL="true", MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(runtime))
    assert completed.returncode == 69
    assert "The container starter did not start" in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert not any(call.startswith("run -d ") or "bind-container" in call for call in calls)


def test_starter_exit_before_socket_ready_refuses_workbench_start(tmp_path: Path) -> None:
    completed, environment = _run_launcher(
        tmp_path, "start", MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        FAKE_STARTER_EXITS_BEFORE_READY="true", MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"))
    assert completed.returncode == 69
    assert "The container starter exited before its socket was ready" in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert "logs --follow starter-instance" in calls
    assert "stop --time 15 starter-instance" in calls
    assert not any(call.startswith("run -d ") or "bind-container" in call for call in calls)


# Decision 123a (OD-470 (bi)): as 0.4.1, the development workbench is reported
# up only once frontend_ready holds; without it start does not report ready.
def test_start_reports_up_only_once_the_frontend_is_ready(tmp_path: Path) -> None:
    completed, environment = _run_launcher(
        tmp_path, "start", MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        FAKE_FRONTEND_DOWN="true", MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"))
    assert completed.returncode == 69
    assert "http://localhost:3000" not in completed.stdout
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert "exec " + "d" * 64 + " python3 scripts/dev-workbench.py status" not in calls


@pytest.mark.parametrize("product", [False, True])
def test_start_takes_only_the_ready_line_and_ends_with_the_container(
    tmp_path: Path, product: bool
) -> None:
    # Not the ready line: compact JSON, a nested member, a member outside an
    # object, an object whose top-level `ready` is false.
    output = "\n".join((
        '{"ready": true}',
        '  "ready": true,',
        "{",
        '  "ready": false,',
        '  "status": {',
        '    "ready": true,',
        "  }",
        "}",
    ))
    completed, environment = _run_launcher(
        tmp_path, "run" if product else "start", MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false", FAKE_FOLLOW_OUTPUT=output,
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"))
    # The output ended (the container stopped): its console tail, no timeout.
    assert completed.returncode == 69
    assert "preserved log" in completed.stderr
    assert "bounded startup timeout" not in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert not any(call.startswith("exec ") and "bind-container" not in call for call in calls)
    assert "logs --timestamps --tail 200 " + "d" * 64 in calls


def test_start_reports_the_timeout_when_no_ready_line_comes(tmp_path: Path) -> None:
    completed, environment = _run_launcher(
        tmp_path, "start", MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        FAKE_FOLLOW_HANGS="true", MANYFORGE_DEV_START_TIMEOUT_SECONDS="1",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"))
    assert completed.returncode == 69
    assert "did not become ready before its bounded startup timeout" in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    assert not any(call.startswith("exec ") and "bind-container" not in call for call in calls)


# Startup A8: one inspection serves the ownership check, the running state
# and the status output.
def test_product_status_inspects_the_container_once(tmp_path: Path) -> None:
    completed, environment = _run_launcher(
        tmp_path, "status", MANYFORGE_DEV_IMAGE="sha256:test", FAKE_PRODUCT_LABEL="true")
    assert completed.returncode == 0, completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    status = calls.index("inspect --format {{json .}}{{\"\\n\"}}{{.State.Running}}|{{.Id}}|{{.Image}}|{{index .Config.Labels \"manyforge.launch-input-digest\"}}|{{index .Config.Labels \"manyforge.launch-instance\"}} manyforge-development-workbench")
    after = calls[status + 1:]
    assert after[0] == ("exec manyforge-development-workbench python3 scripts/dev-workbench.py status "
                        "--operator-runtime --composer-port 9000")
    # The status row is rendered inside the running container (OD-542).
    assert len(after) == 2 and after[1].startswith(
        "exec manyforge-development-workbench python3 -m scripts.lib.launcher_helper operator-status ")


# As 0.4.1 (decision 124, OD-470 (bi)): a summary that is not a stopped
# container's is refused before anything is prepared.
def test_capture_refuses_a_summary_of_a_running_container_before_preparing(tmp_path: Path) -> None:
    completed, environment = _run_launcher(tmp_path, "stop", "--keep-evidence", FAKE_SUMMARY_RUNNING="true")
    assert completed.returncode == 69
    assert "Container is no longer stopped" in completed.stderr
    assert "Could not inspect the stopped-container capture" in completed.stderr
    assert "capture failed, container retained" in completed.stderr
    assert "Could not prepare" not in completed.stderr
    evidence = tmp_path / "container/manyforge-state/evidence"
    assert not evidence.exists() or not any(evidence.iterdir())
    assert not Path(environment["FAKE_DOCKER_REMOVED"]).exists()


# Startup A5: the entrypoint's pinocchio lookup stops at the first match
# (-quit), the one `find | head -1` took.
def test_full_entrypoint_takes_the_first_pinocchio_match(tmp_path: Path) -> None:
    venv = tmp_path / "venv"
    (venv / "bin").mkdir(parents=True)
    (venv / "bin/activate").write_text("")
    for prefix in ("one", "two", "three"):
        cmake = venv / prefix / "lib/cmake/pinocchio"
        cmake.mkdir(parents=True)
        (cmake / "pinocchioConfig.cmake").write_text("")
    first = subprocess.run(
        ["bash", "-c", f"find {venv} -name pinocchioConfig.cmake -printf '%h\\n' | head -1"],
        capture_output=True, text=True, check=True).stdout.strip()
    build = tmp_path / "build"
    build.mkdir()
    completed = subprocess.run(
        ["bash", str(REPOSITORY_ROOT / "docker-entrypoint.ros-jazzy-full.sh"),
         "printenv", "CMAKE_PREFIX_PATH"],
        env={"PATH": os.environ["PATH"], "MANYFORGE_VENV": str(venv),
             "MANYFORGE_BUILD_DIR": str(build), "ROS_DISTRO": "absent"},
        capture_output=True, text=True, check=False)
    assert completed.returncode == 0, completed.stderr
    prefix = str(Path(first).parents[2])
    assert completed.stdout.startswith(f"/usr/local:{prefix}:")


def test_od542_run_uses_one_helper_container_and_exec_bind(tmp_path: Path) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    (launcher.parents[1] / "VERSION").write_text("0.5.0\n")
    environment = _fake_docker_environment(
        tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"),
    )
    completed = subprocess.run(
        ["bash", str(launcher), "run"],
        cwd=tmp_path, env=environment, capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 0, completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    helpers = [c for c in calls if c.startswith("run --rm ") and "scripts.lib.launcher_helper" in c]
    assert len(helpers) == 1, helpers
    assert "--network none" in helpers[0]
    assert "--read-only" in helpers[0]
    assert "--locked-identity " in helpers[0]
    assert "start-prep" in helpers[0]
    exec_binds = [c for c in calls if c.startswith("exec ") and "bind-container" in c]
    assert len(exec_binds) == 1, exec_binds
    assert "--locked-identity " in exec_binds[0]


def test_od542_missing_image_fails_fast_without_host_python_fallback(tmp_path: Path) -> None:
    launcher = _copy_writable_launcher(tmp_path)
    environment = _fake_docker_environment(
        tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="ghcr.io/pastoriomarco/manyforge:0.5.0",
        FAKE_HELPER_IMAGE_ABSENT="true",
        FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"),
    )
    completed = subprocess.run(
        ["bash", str(launcher), "collect", "--list"],
        cwd=tmp_path, env=environment, capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 69
    assert "docker pull ghcr.io/pastoriomarco/manyforge:0.5.0" in completed.stderr


def test_od543_rtprio_constant_covers_every_configured_thread_priority(tmp_path: Path) -> None:
    launcher_text = LAUNCHER.read_text(encoding="utf-8")
    match = re.search(r"^readonly rtprio_limit=([0-9]+)$", launcher_text, re.M)
    assert match is not None, "compose-dev.sh must define readonly rtprio_limit=<N>"
    rtprio_limit = int(match.group(1))
    assert 50 <= rtprio_limit <= 90

    # Every configured thread_priority in lane settings or controller YAML must be <= rtprio_limit.
    configured: list[tuple[Path, int]] = []
    for path in list(REPOSITORY_ROOT.rglob("*.yaml")) + list(REPOSITORY_ROOT.rglob("*.yml")):
        if ".git" in path.parts or "node_modules" in path.parts:
            continue
        text = path.read_text(encoding="utf-8", errors="ignore")
        for m in re.finditer(r"^\s*thread_priority:\s*\"?([0-9]+)\"?", text, re.M):
            configured.append((path, int(m.group(1))))
    assert configured, "expected at least one configured thread_priority"
    for path, value in configured:
        assert value <= rtprio_limit, f"{path}: thread_priority {value} exceeds rtprio_limit {rtprio_limit}"

    # docker-compose.yaml must grant the same rtprio constant.
    compose_text = (REPOSITORY_ROOT / "docker-compose.yaml").read_text(encoding="utf-8")
    compose_rtprios = [int(x) for x in re.findall(r"^\s*rtprio:\s*([0-9]+)\s*$", compose_text, re.M)]
    assert compose_rtprios and all(v == rtprio_limit for v in compose_rtprios)

    # Launcher passes --ulimit rtprio=<limit>:<limit> and never --cpu-rt-runtime.
    launcher = _copy_writable_launcher(tmp_path)
    (launcher.parents[1] / "VERSION").write_text("0.5.0\n")
    environment = _fake_docker_environment(
        tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(tmp_path / "runtime"),
    )
    completed = subprocess.run(
        ["bash", str(launcher), "run"],
        cwd=tmp_path, env=environment, capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 0, completed.stderr
    serve = next(c for c in Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines() if c.startswith("run -d "))
    assert f"--ulimit rtprio={rtprio_limit}:{rtprio_limit}" in serve
    assert "--cpu-rt-runtime" not in serve


@pytest.mark.parametrize("range_value", ["LOCALHOST", "SUBNET", "OFF"])
def test_operator_ros_variables_reach_the_workbench_and_not_the_starter(tmp_path: Path, range_value: str) -> None:
    """OD-672: the operator's ROS variables reach the workbench (manual discovery there); the starter gives
    each container the session's configuration from its ROS folder instead of the launcher's shell."""
    launcher = _copy_writable_launcher(tmp_path)
    (launcher.parents[1] / "VERSION").write_text("0.5.0\n")
    root = tmp_path / "runtime"
    environment = _fake_docker_environment(
        tmp_path,
        FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="sha256:test",
        FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(root),
        RMW_IMPLEMENTATION="rmw_cyclonedds_cpp",
        ROS_DOMAIN_ID="17",
        ROS_AUTOMATIC_DISCOVERY_RANGE=range_value,
        FASTDDS_BUILTIN_TRANSPORTS="UDPv4",
    )
    completed = subprocess.run(
        ["bash", str(launcher), "run"],
        cwd=tmp_path, env=environment, capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 0, completed.stderr
    # The shared-memory note moved to the workbench's ROS start-up line (it knows the effective middleware).
    assert "enables Fast DDS shared memory" not in completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    serve = next(call for call in calls if call.startswith("run -d "))
    for name in ("ROS_AUTOMATIC_DISCOVERY_RANGE", "RMW_IMPLEMENTATION", "ROS_DOMAIN_ID", "FASTDDS_BUILTIN_TRANSPORTS"):
        assert f"--env {name}" in serve
    starter = next(call for call in calls if "-m manyforge_container_starter " in call)
    folder = os.path.realpath(root) + "/current/ros-discovery"
    # Only the session's ROS folder, created by start preparation before the starter mounts it.
    assert f"-v {folder}:{folder}:ro" in starter and f"--ros-discovery {folder}" in starter
    assert Path(folder).is_dir(), completed.stderr
    assert "--env ROS_" not in starter and "--env RMW_" not in starter


@pytest.mark.parametrize("asks", [False, True])
def test_the_router_starts_when_the_workbench_asks_with_the_sessions_settings(tmp_path, asks):
    """The workbench asks only when Zenoh is effective (site or operator); the launcher no longer reads its own
    RMW_IMPLEMENTATION for it."""
    launcher = _copy_writable_launcher(tmp_path)
    (launcher.parents[1] / "VERSION").write_text("0.5.0\n")
    root = tmp_path / "runtime"
    environment = _fake_docker_environment(
        tmp_path, FAKE_WORKSPACE=str(launcher.parents[1]),
        MANYFORGE_DEV_IMAGE="sha256:test", FAKE_CONTAINER_PRESENT="false",
        MANYFORGE_DEV_RUNTIME_STATE_ROOT=str(root),
        FAKE_FOLLOW_OUTPUT=('manyforge-zenoh-router-required\n' if asks else '') +
                           '{\n  "ready": true,\n  "timing": {}\n}',
    )
    environment.pop("RMW_IMPLEMENTATION", None)
    completed = subprocess.run(
        ["bash", str(launcher), "run"], cwd=tmp_path, env=environment,
        capture_output=True, text=True, check=False,
    )
    assert completed.returncode == 0, completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    serve = next(call for call in calls if call.startswith("run -d "))
    routers = [call for call in calls if "rmw_zenohd" in call]
    assert len(routers) == int(asks)
    if asks:
        router = routers[0]
        discovery = root / "current/ros-discovery"
        assert "--network host" in router and "--rm" in router
        assert "--pid=container:" + "d" * 64 in router
        assert f"--env-file {discovery}/router.env" in router
        # The router's settings come from router.env alone: no discovery folder mount.
        assert "/tmp/manyforge-discovery" not in router
        assert f"-v {discovery}/router.pid:/tmp/router.pid" in router
        assert "RMW_IMPLEMENTATION" not in router and "ZENOH_ROUTER_CONFIG_URI" not in router
        assert "--entrypoint /bin/bash sha256:test" in router
        assert "source /opt/ros/lyrical/setup.bash" in router
        assert "docker.sock" not in router
        assert calls.index(serve) < calls.index(router)


def test_a_start_names_the_peer_kits_of_the_session(tmp_path):
    text = LAUNCHER.read_text()
    function = text[text.index("print_peer_kits() {"):]
    function = function[:function.index("\n}\n") + 3]
    kits = tmp_path / "current/ros-discovery/peer-kits"
    for name in ("laptop", "192.168.1.50"):
        (kits / name).mkdir(parents=True)
    completed = subprocess.run(["bash", "-c", function + 'runtime_root="$1"; print_peer_kits', "bash",
                                str(tmp_path)], capture_output=True, text=True, check=True)
    assert completed.stdout.splitlines() == [
        f"ROS peer kit for {name}: {kits / name} (copy it to that machine; source ros.env.sh there)"
        for name in ("192.168.1.50", "laptop")]
    empty = subprocess.run(["bash", "-c", function + 'runtime_root="$1"; print_peer_kits', "bash",
                            str(tmp_path / "none")], capture_output=True, text=True, check=True)
    assert empty.stdout == ""


def test_od542_operator_wrapper_local_and_remote_docker_host(tmp_path: Path) -> None:
    fake_home = tmp_path / "home"
    (fake_home / ".ssh").mkdir(parents=True)
    fake_bin = tmp_path / "bin"
    fake_bin.mkdir()
    calls_file = tmp_path / "calls.txt"
    docker = fake_bin / "docker"
    docker.write_text(
        f"""#!/usr/bin/env bash
set -euo pipefail
printf '%s\\n' "$*" >> "{calls_file}"
if [[ "${{1:-}}" == "image" ]]; then
  printf 'sha256:optest\\n'
fi
""",
        encoding="utf-8",
    )
    docker.chmod(0o755)
    env = {
        "PATH": f"{fake_bin}:{os.environ.get('PATH', '')}",
        "HOME": str(fake_home),
        "MANYFORGE_OPERATOR_IMAGE": "sha256:optest",
    }
    # Local Docker host: --network none, no SSH mount.
    res_local = subprocess.run(
        ["bash", str(REPOSITORY_ROOT / "scripts/manyforge-operator"), "--help"],
        cwd=tmp_path, env=env, capture_output=True, text=True, check=False,
    )
    assert res_local.returncode == 0, res_local.stderr
    local_run = [l for l in calls_file.read_text().splitlines() if l.startswith("run ")][-1]
    assert "--network none" in local_run
    assert "--read-only" in local_run
    assert ".ssh" not in local_run

    # Remote Docker host: --network host, DOCKER_HOST forwarded, ~/.ssh mounted :ro.
    calls_file.write_text("")
    env_remote = {**env, "DOCKER_HOST": "ssh://isaac-host"}
    res_remote = subprocess.run(
        ["bash", str(REPOSITORY_ROOT / "scripts/manyforge-operator"), "--help"],
        cwd=tmp_path, env=env_remote, capture_output=True, text=True, check=False,
    )
    assert res_remote.returncode == 0, res_remote.stderr
    remote_run = [l for l in calls_file.read_text().splitlines() if l.startswith("run ")][-1]
    assert "--network host" in remote_run
    assert "-e DOCKER_HOST=ssh://isaac-host" in remote_run
    assert f"-v {fake_home / '.ssh'}:/tmp/.ssh:ro" in remote_run


@pytest.mark.parametrize("same_root", [False, True])
def test_capture_rotates_unless_a_running_container_uses_the_same_state_folder(tmp_path: Path, same_root: bool) -> None:
    root = tmp_path / "container/manyforge-state"
    root.mkdir(parents=True)
    bound = root if same_root else tmp_path / "another-state"
    completed, environment = _run_launcher(
        tmp_path, "stop", FAKE_ACTUAL_STATE_ROOT=str(root), FAKE_BOUND_STATE_ROOT=str(bound))
    assert completed.returncode == 0, completed.stderr
    calls = Path(environment["FAKE_DOCKER_CALLS"]).read_text().splitlines()
    capture = next(call for call in calls if call.startswith("run --rm ") and "stop-capture" in call)
    assert ("--rotate" in capture) is (not same_root)
    assert ("retention skipped: state root has another live user" in completed.stderr) is same_root
