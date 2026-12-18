"""Process-boundary qualification for Manager, API, CLI, and Composer."""

from __future__ import annotations

from contextlib import contextmanager
from concurrent.futures import ThreadPoolExecutor
import json
import secrets
from tempfile import TemporaryDirectory
import hashlib
import os
from pathlib import Path
import select
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
from typing import Callable, Iterator

import pytest

from manyforge_headless_api.process_tests.manager_shutdown import wait_manager_exit
from manyforge_headless_api.process_tests.control_client_fixture import composer_snapshot_stream

from manyforge_headless_api.client import HeadlessClientError, HeadlessHttpClient
import manyforge_headless_py

from manyforge_headless_api.manager import ManagerCommandClient
from manyforge_headless_api.models import ManagerDeploymentCandidatePreviewRequest, PreparedScenarioOrigin
from manyforge_headless_api.private_transport import PinnedRunRoot
from manyforge_headless_api.program_runner_client import ProgramRunnerClient
from manyforge_operator.application_processes import (
    ApplicationProcess,
    MANAGER_APPLICATION_PROCESS_EXITED,
    START_AFTER_BASELINE,
    write_document,
)
from manyforge_operator.filesystem_roots import (
    filesystem_roots_value,
    launch_filesystem_roots,
    shipped_content_roots,
)

# ManyForge's own content root: this checkout.
_REPOSITORY_ROOT = Path(__file__).resolve().parents[2]


CATALOG = Path("/workspace/manyforge_headless/resources/operator-alarm-catalog.v1.yaml")
NODE_CATALOG = Path("/workspace/manyforge_behavior/resources/node_catalog.yaml")
NODE_ENVIRONMENT_MANIFEST = Path(
    "/workspace/manyforge_behavior/resources/node_environment_manifest.yaml"
)


def _manager_client(manager_run_root: Path) -> ManagerCommandClient:
    return ManagerCommandClient(
        manyforge_headless_py.Gateway(None, str(manager_run_root), attribution="http")
    )


def _request_key() -> str:
    """A client's HTTP request key: 16 random bytes as 32 hex (contract 1.4)."""

    return secrets.token_hex(16)


def _command_end(
    read_status: Callable[[], dict], member: str, row: dict, *, timeout_seconds: float
) -> tuple[dict, dict]:
    """Follow one command row (OD-214) by its ``request_key`` in the status
    ``read_status`` returns, under ``member``, to its end: the ended row and
    the status that showed it."""

    key = row["request_key"]
    deadline = time.monotonic() + timeout_seconds
    while True:
        status = read_status()
        commands = status[member]
        current = next(
            (
                candidate
                for candidate in (commands["in_progress"], *commands["ended"])
                if candidate is not None and candidate["request_key"] == key
            ),
            None,
        )
        assert current is not None, (key, commands)
        if current["end"] is not None:
            return current, status
        assert time.monotonic() < deadline, f"command did not end: {current!r}"
        time.sleep(0.01)


def _runner_command_end(
    client: HeadlessHttpClient, reply: dict, *, timeout_seconds: float = 30.0
) -> tuple[dict, dict]:
    """A runner command's reply row followed in ``runner_commands`` of the
    cycle status (Headless or Composer) to its end."""

    assert reply["schema_version"] == "manyforge.program_command_reply.v1", reply
    return _command_end(
        client.program_cycle_status,
        "runner_commands",
        reply["command"],
        timeout_seconds=timeout_seconds,
    )


def _runner_command_succeeded(
    client: HeadlessHttpClient, reply: dict, *, timeout_seconds: float = 30.0
) -> tuple[dict, dict]:
    row, cycle = _runner_command_end(client, reply, timeout_seconds=timeout_seconds)
    assert row["end"]["outcome"] == "succeeded", row
    return row, cycle


def _started_run(row: dict, cycle: dict) -> dict:
    """The run an Execute started, from the cycle status that showed its
    ``start`` row ended ``succeeded``."""

    assert row["kind"] == "start" and row["end"]["outcome"] == "succeeded", row
    run = cycle["run"]
    assert run is not None and run["capture"]["program_run_id"] == cycle["program_run_id"], cycle
    return run


def _apply_command(
    composer: HeadlessHttpClient, path: str, body: dict, *, timeout_seconds: float
) -> dict:
    """Send one Apply, Revert, Load or New with a fresh key; its row
    followed in ``apply_commands`` of the Deployment workspace to its end."""

    key = _request_key()
    reply = composer.request("POST", path, body={**body, "request_key": key})
    assert reply["schema_version"] == "manyforge.apply_command_reply.v1", reply
    # The Composer keeps the client's key for its own rows.
    assert reply["command"]["request_key"] == key, reply
    row, _ = _command_end(
        lambda: composer.request("GET", "/api/deployment/workspace"),
        "apply_commands",
        reply["command"],
        timeout_seconds=timeout_seconds,
    )
    return row


def _required_path(name: str) -> Path:
    raw = os.environ.get(name)
    if not raw:
        raise RuntimeError(f"{name} is required for process qualification")
    path = Path(raw)
    if not path.exists():
        raise RuntimeError(f"{name} does not exist: {path}")
    return path


def keep_failure_evidence(root: Path) -> None:
    """Copy a failed stack's logs, controller-launch files and SQLite journals
    out of its temporary root, when the lane names
    MANYFORGE_PROCESS_TEST_EVIDENCE_ROOT."""

    raw = os.environ.get("MANYFORGE_PROCESS_TEST_EVIDENCE_ROOT")
    if not raw:
        return
    test = os.environ.get("PYTEST_CURRENT_TEST", "unknown").split(" ", 1)[0]
    target = Path(raw) / test.replace("/", "_").replace("::", "__")
    copied = 0
    skipped = 0
    readiness_files: list[dict[str, str]] = []
    for path in root.rglob("*"):
        if path.is_file() and not path.is_symlink() and (
            path.suffix in {".log", ".sqlite3", ".sqlite3-wal", ".sqlite3-shm"}
            or path.name.startswith("controller_launch")
            or path.name == "startup-timeout-diag.json"
            or path.name == "readiness-last-snapshot.json"
        ):
            destination = target / path.relative_to(root)
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, destination)
            copied += 1
            if path.name == "readiness-last-snapshot.json":
                readiness_files.append({
                    "path": str(path.relative_to(root)),
                    "sha256": hashlib.sha256(destination.read_bytes()).hexdigest(),
                })
        elif path.is_file() or path.is_symlink():
            skipped += 1
    target.mkdir(parents=True, exist_ok=True)
    (target / "failure-copy-summary.json").write_text(json.dumps({
        "copied_file_count": copied, "skipped_file_count": skipped,
        "readiness_files": readiness_files,
    }, sort_keys=True) + "\n", encoding="utf-8")


def _drain_into(source, destination_fd: int) -> None:
    """Copy one process's piped output into the stack log until EOF."""

    try:
        with source:
            while chunk := source.read1(65536):
                view = memoryview(chunk)
                while view:
                    view = view[os.write(destination_fd, view):]
    except (OSError, ValueError):
        pass
    finally:
        os.close(destination_fd)


def _free_loopback_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind(("127.0.0.1", 0))
        return int(listener.getsockname()[1])


class ProcessStack:
    def __init__(
        self,
        root: Path,
        *,
        package_root: Path | None = None,
        cell_id: str = "canonical_empty_cell",
        program_path: Path | None = None,
        composer_fs_roots: tuple[Path, ...] | None = None,
        # The Manager's status tick advances every 500 ms; a budget below it
        # reports a healthy Manager as not answering. The product's default.
        freshness_milliseconds: int = 2_000,
        enable_program_runner: bool = False,
    ) -> None:
        self.root = root
        self.manager_root = root / "manager"
        self.manager_run_root = root / "manager-run"
        self.execution_state_root = root / "execution-state"
        self.execution_run_root = root / "execution-run"
        self.artifact_root = root / "artifacts"
        for path in (
            self.manager_root,
            self.manager_run_root,
            self.execution_state_root,
            self.execution_run_root,
            self.artifact_root,
        ):
            path.mkdir()
        self.program_runner_liveness_socket = self.manager_run_root / "program-runner-liveness.sock"
        self.history_directory = root / "history"
        self.history_directory.mkdir()
        # The Manager mints A and passes it to both supervised processes.
        self.application_start_id: str
        self.manager_executable = _required_path("MANYFORGE_MANAGER_DAEMON")
        # The Program engine is built in the Manager's graph and installed
        # beside it (contract 1; S2.5): the Program runner of this stack.
        self.program_engine_executable = self.manager_executable.parent / "manyforge_program_engine"
        self.persistent_key_register_directory = root / "program-runner"
        self.package_root = package_root or _required_path("MANYFORGE_CANONICAL_EMPTY_PACKAGE_ROOT")
        self.manager_package_root = _required_path("MANYFORGE_CANONICAL_EMPTY_PACKAGE_ROOT")
        self.manager_admission_filename: str | None = None
        self.fixture_metadata: dict | None = None
        if not self.package_root.exists():
            raise RuntimeError(f"retained package root does not exist: {self.package_root}")
        self.cell_id = cell_id
        self.program_path = program_path
        self.composer_fs_roots = composer_fs_roots
        self.freshness_milliseconds = freshness_milliseconds
        self.enable_program_runner = enable_program_runner
        self.port = _free_loopback_port()
        self.composer_port = _free_loopback_port()
        self.base_url = f"http://127.0.0.1:{self.port}"
        self.composer_url = f"http://127.0.0.1:{self.composer_port}"
        self.manager: subprocess.Popen[bytes] | None = None
        self.composer: subprocess.Popen[bytes] | None = None
        self.log = (root / "process-stack.log").open("wb")
        self._log_drains: list[threading.Thread] = []

    def prepare_native_manager_fixture(
        self,
        *,
        metadata_environment: str = "MANYFORGE_MANAGER_APPLY_METADATA",
        package_environment: str = "MANYFORGE_MANAGER_APPLY_PACKAGE_ROOT",
    ) -> None:
        metadata_path = _required_path(metadata_environment)
        metadata = json.loads(metadata_path.read_text(encoding="utf-8"))
        assert isinstance(metadata, dict)
        assert metadata["cell_id"] == self.cell_id
        self.fixture_metadata = metadata
        self.manager_admission_filename = metadata["admission_filename"]
        assert isinstance(self.manager_admission_filename, str)
        # A copied immutable fixture remains the selected Manager package.
        # The environment path names its source metadata, not a second root.
        _required_path(package_environment)
        self.prepare_native_package(self.manager_admission_filename)

    def prepare_native_package(
        self, admission_filename: str, *, ros2_control: bool = False
    ) -> None:
        """Install one exact retained package's selected process executables.

        The selected product uses the ROS execution host beside Manager.
        The caller's environment must carry the sourced ROS bringup overlay,
        which Manager's children inherit. The legacy keyword is retained for
        existing callers; executable selection always follows the ROS lane.
        """

        self.manager_admission_filename = admission_filename
        self.manager_package_root = self.package_root
        assert (self.manager_package_root / admission_filename).is_file()

        installed_root = self.root / "installed-targets"
        installed_root.mkdir(exist_ok=True)
        installed_sources = {
            "manyforge_manager_daemon": self.manager_executable,
            "manyforge_ros2_control_execution_host": _required_path(
                "MANYFORGE_ROS2_CONTROL_EXECUTION_HOST"
            ),
            "manyforge_roboplan_candidate_worker": _required_path(
                "MANYFORGE_ROBOPLAN_CANDIDATE_WORKER"
            ),
        }
        for installed_name, source in installed_sources.items():
            assert source.is_file() and os.access(source, os.X_OK)
            shutil.copy2(source, installed_root / installed_name)
        self.manager_executable = installed_root / "manyforge_manager_daemon"

    def start_manager(self) -> None:
        assert self.manager is None
        # OD-541: only the Manager can hand each producer its end of the
        # execution host's urgent socketpair. Composer remains independent.
        processes = [ApplicationProcess("headless", self._api_argv())]
        # A native host sends Hello to both peers even without the HTTP
        # Program surface. The canonical-empty fixture has no execution
        # host and hence no execution-engine socket for a runner to join.
        if self.manager_admission_filename is not None or self.enable_program_runner:
            self.persistent_key_register_directory.mkdir(mode=0o700, exist_ok=True)
            processes.append(
                ApplicationProcess(
                    "program_runner", self._program_runner_argv(), start=START_AFTER_BASELINE
                )
            )
        application_processes = write_document(self.root / "application-processes.json", processes)
        command = [
            str(self.manager_executable),
            "--install-root",
            str(self.manager_package_root),
            "--activation-root",
            str(self.artifact_root),
            "--manager-state-root",
            str(self.manager_root),
            "--manager-run-root",
            str(self.manager_run_root),
            "--execution-state-root",
            str(self.execution_state_root),
            "--execution-run-root",
            str(self.execution_run_root),
            "--application-processes",
            str(application_processes),
            "--reconciliation-period-ms",
            "20",
            # The run-start reads and check (S1.10), as Headless reads them.
            "--artifact-root",
            str(self.artifact_root),
            "--node-catalog-path",
            str(NODE_CATALOG),
            "--node-environment-manifest-path",
            str(NODE_ENVIRONMENT_MANIFEST),
            # History is the Manager's (S1.10b).
            "--historian-directory",
            str(self.history_directory),
        ]
        if self.manager_admission_filename is not None:
            command.extend(
                (
                    "--canonical-empty-admission-filename",
                    self.manager_admission_filename,
                )
            )
        if self.enable_program_runner:
            command.extend(
                (
                    "--program-runner-liveness-socket",
                    str(self.program_runner_liveness_socket),
                )
            )
        # A pipe, as in production (journald): the execution host inherits
        # this stdout and forwards its controller-launch children's output
        # only to a pipe, never to a regular file.
        self.manager = subprocess.Popen(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        assert self.manager.stdout is not None
        drain = threading.Thread(
            target=_drain_into,
            args=(self.manager.stdout, os.dup(self.log.fileno())),
            name="manager-output-drain",
            daemon=True,
        )
        drain.start()
        self._log_drains.append(drain)

    def _api_argv(self) -> tuple[str, ...]:
        command = [
            sys.executable,
            "-m",
            "manyforge_headless_api",
            "serve",
            "--host",
            "127.0.0.1",
            "--port",
            str(self.port),
            "--install-root",
            str(self.package_root),
            "--artifact-root",
            str(self.artifact_root),
            "--node-catalog-path",
            str(NODE_CATALOG),
            "--node-environment-manifest-path",
            str(NODE_ENVIRONMENT_MANIFEST),
            "--alarm-catalog-path",
            str(CATALOG),
            "--historian-directory",
            str(self.history_directory),
            "--manager-run-root",
            str(self.manager_run_root),
            "--execution-run-root",
            str(self.execution_run_root),
            "--cell-id",
            self.cell_id,
            "--freshness-ms",
            str(self.freshness_milliseconds),
        ]
        if self.manager_admission_filename is not None:
            command.extend(
                (
                    "--canonical-empty-admission-filename",
                    self.manager_admission_filename,
                )
            )
        if self.enable_program_runner:
            command.extend(
                (
                    "--program-runner-socket-root",
                    str(self.manager_run_root),
                    "--program-runner-timeout-s",
                    "8",
                )
            )
        activation_preparer = os.environ.get("MANYFORGE_ACTIVATION_PREPARER")
        if activation_preparer:
            command.extend(
                (
                    "--activation-preparer",
                    str(_required_path("MANYFORGE_ACTIVATION_PREPARER")),
                    "--activation-preparer-capability-root",
                    str(Path(__file__).parents[2]),
                    "--activation-preparer-activation-root",
                    str(self.artifact_root),
                )
            )
        return tuple(command)

    def start_api(self) -> dict:
        """Join the Manager's immediate launch before using the API."""
        if not self.enable_program_runner:
            self.application_start_id = self._wait_engine_links()
        return self.wait_manager_source()

    def _wait_engine_links(self, timeout_seconds: float = 30.0) -> str:
        """The Manager's ``A`` once the engine's links are served.

        The engine connects to the execution host's and the Manager's engine
        sockets at its start, and each link's hello carries the Manager's
        ``A`` (contract 1; in the product the Manager's supervisor starts it
        with that ``A``). The Manager's status stream names it in its first
        frame (the snapshot)."""

        host = self.execution_run_root / "execution-engine.sock"
        manager = self.manager_run_root / "manager-engine.sock"
        status = self.manager_run_root / "manager-status.sock"
        run_root = PinnedRunRoot(self.manager_run_root)
        deadline = time.monotonic() + timeout_seconds
        last_error: Exception | None = None
        while time.monotonic() < deadline:
            self._check_manager()
            if status.is_socket() and (
                not self.enable_program_runner or (host.is_socket() and manager.is_socket())
            ):
                try:
                    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as client:
                        client.settimeout(1.0)
                        with run_root.socket_address(status.name) as address:
                            client.connect(address)
                        snapshot = json.loads(client.recv(1024 * 1024))
                    return str(snapshot["application_start_id"])
                except (OSError, ValueError, KeyError) as error:
                    last_error = error
            time.sleep(0.01)
        diag: dict[str, object] = {
            "timeout_seconds": timeout_seconds,
            "last_error": repr(last_error) if last_error is not None else None,
            "sockets": {
                "execution_engine": host.is_socket(),
                "manager_engine": manager.is_socket(),
                "manager_status": status.is_socket(),
            },
            "dirs": {
                "manager": sorted(p.name for p in self.manager_root.iterdir()),
                "manager_run": sorted(p.name for p in self.manager_run_root.iterdir()),
                "execution_state": sorted(p.name for p in self.execution_state_root.iterdir()),
                "execution_run": sorted(p.name for p in self.execution_run_root.iterdir()),
                "history": sorted(p.name for p in self.history_directory.iterdir()),
            },
        }
        if self.manager is not None:
            pid = self.manager.pid
            wchan = None
            try:
                wchan = Path(f"/proc/{pid}/wchan").read_text(encoding="utf-8", errors="replace").strip()
            except OSError:
                pass
            diag["manager"] = {
                "pid": pid,
                "returncode": self.manager.poll(),
                "wchan": wchan,
            }
        (self.root / "startup-timeout-diag.json").write_text(
            json.dumps(diag, sort_keys=True, indent=2) + "\n", encoding="utf-8"
        )
        raise RuntimeError(
            f"the Program engine's links were not served: {last_error} (diag={json.dumps(diag, sort_keys=True)})"
        )

    def _program_runner_argv(self) -> tuple[str, ...]:
        command = (
            str(self.program_engine_executable),
            "--manager-run-root",
            str(self.manager_run_root),
            "--execution-run-root",
            str(self.execution_run_root),
            "--persistent-key-register-directory",
            str(self.persistent_key_register_directory),
        )
        if self.enable_program_runner:
            command += (
                "--manager-liveness-socket", str(self.program_runner_liveness_socket),
                "--cell-id", self.cell_id,
            )
        return command

    def start_program_runner(self) -> None:
        """Join the Manager's baseline launch and adopt its A for clients."""
        assert self.enable_program_runner
        self.application_start_id = self._wait_engine_links()

    def wait_program_runner(self, timeout_seconds: float = 8.0) -> dict:
        assert self.enable_program_runner
        deadline = time.monotonic() + timeout_seconds
        last_error: Exception | None = None
        while time.monotonic() < deadline:
            self._check_manager()
            try:
                with ProgramRunnerClient(
                    self.manager_run_root,
                    application_start_id=self.application_start_id,
                    timeout_seconds=0.25,
                ) as client:
                    return client.runs(active_only=True, limit=1)
            except Exception as error:
                last_error = error
            time.sleep(0.01)
        raise RuntimeError(f"Program runner did not become available: {last_error}")

    def wait_complete(
        self,
        expected: bool,
        timeout_seconds: float = 8.0,
        *,
        unavailable_section: str | None = None,
    ) -> dict:
        deadline = time.monotonic() + timeout_seconds
        last_error: Exception | None = None
        while time.monotonic() < deadline:
            self._check_manager()
            try:
                with HeadlessHttpClient(
                    self.base_url,
                    timeout_seconds=0.25,
                ) as client:
                    runtime = client.runtime()
                unavailable = runtime.get("unavailable_sections")
                section_observed = unavailable_section is None or (
                    isinstance(unavailable, list) and unavailable_section in unavailable
                )
                if runtime.get("complete") is expected and section_observed:
                    return runtime
            except HeadlessClientError as exc:
                last_error = exc
            time.sleep(0.01)
        raise RuntimeError(f"runtime did not reach complete={expected}: {last_error}")

    def _check_manager(self) -> None:
        # A supervised process exit ends this application (OD-122).
        assert self.manager is not None
        if self.manager.poll() is not None:
            recent = (self.root / "process-stack.log").read_text(
                encoding="utf-8", errors="replace"
            ).splitlines()[-20:]
            raise RuntimeError(
                f"Manager exited with {self.manager.returncode}: " + " | ".join(recent)
            )

    def wait_manager_source(self, timeout_seconds: float = 8.0) -> dict:
        deadline = time.monotonic() + timeout_seconds
        last_error: Exception | None = None
        while time.monotonic() < deadline:
            self._check_manager()
            try:
                with HeadlessHttpClient(
                    self.base_url,
                    timeout_seconds=0.25,
                ) as client:
                    return client.manager_status()
            except HeadlessClientError as exc:
                last_error = exc
            time.sleep(0.01)
        raise RuntimeError(f"Manager source did not become available: {last_error}")

    def wait_authoring_admission(
        self,
        timeout_seconds: float = 8.0,
        *,
        expected_allowed: bool | None = None,
    ) -> dict:
        deadline = time.monotonic() + timeout_seconds
        last_error: Exception | None = None
        while time.monotonic() < deadline:
            self._check_manager()
            try:
                with HeadlessHttpClient(
                    self.base_url,
                    timeout_seconds=0.25,
                ) as client:
                    admission = client.authoring_admission()
                if (
                    expected_allowed is None
                    or admission.get("authoring_allowed") is expected_allowed
                ):
                    return admission
                last_error = RuntimeError(f"last authoring admission was {admission!r}")
            except HeadlessClientError as error:
                last_error = error
            time.sleep(0.01)
        raise RuntimeError(f"authoring admission did not become available: {last_error}")

    def start_composer(self) -> None:
        assert self.composer is None
        command = [
            sys.executable,
            "-m",
            "manyforge_composer",
            "--host",
            "127.0.0.1",
            "--port",
            str(self.composer_port),
            "--headless-api-url",
            self.base_url,
            "--headless-api-timeout-s",
            "8",
            "--application-start-id",
            self.application_start_id,
        ]
        if self.program_path is not None:
            command.extend(("--program-path", str(self.program_path)))
        environment = os.environ.copy()
        if self.composer_fs_roots is not None:
            # ManyForge's shipped content (examples and their model sources)
            # is always allowed, as in every launch.
            environment["MANYFORGE_FS_ROOTS"] = filesystem_roots_value(
                launch_filesystem_roots(
                    *self.composer_fs_roots, *shipped_content_roots(_REPOSITORY_ROOT)
                )
            )
        self.composer = subprocess.Popen(
            command,
            stdout=self.log,
            stderr=subprocess.STDOUT,
            env=environment,
        )

    def wait_composer(self, timeout_seconds: float = 8.0) -> dict:
        deadline = time.monotonic() + timeout_seconds
        last_error: Exception | None = None
        while time.monotonic() < deadline:
            if self.composer is not None and self.composer.poll() is not None:
                self.log.flush()
                recent = (self.root / "process-stack.log").read_text(
                    encoding="utf-8", errors="replace"
                ).splitlines()[-20:]
                raise RuntimeError(
                    f"Composer exited with {self.composer.returncode}: "
                    + " | ".join(recent)
                )
            try:
                with HeadlessHttpClient(
                    self.composer_url,
                    timeout_seconds=0.25,
                ) as client:
                    return client.runtime()
            except HeadlessClientError as exc:
                last_error = exc
            time.sleep(0.01)
        raise RuntimeError(f"Composer did not become available: {last_error}")

    def kill_composer(self) -> None:
        assert self.composer is not None
        self.composer.kill()
        self.composer.wait(timeout=5)
        self.composer = None

    def _kill_supervised(self, command: tuple[str, ...]) -> int:
        """Kill the exact child of this Manager. Only the Manager can reap it."""
        self._check_manager()
        assert self.manager is not None
        parent = self.manager.pid
        argv = (*command, "--application-start-id", self.application_start_id)
        expected = b"".join(os.fsencode(arg) + b"\0" for arg in argv)
        # Thor's kernel does not expose /proc/.../children. Verify both
        # the parent and the full command on the process pinned by pidfd.
        for process in Path("/proc").glob("[0-9]*"):
            try:
                fd = os.pidfd_open(int(process.name))
            except ProcessLookupError:
                continue
            try:
                if f"PPid:\t{parent}" not in (process / "status").read_text().splitlines():
                    continue
                if (process / "cmdline").read_bytes() != expected:
                    continue
                signal.pidfd_send_signal(fd, signal.SIGKILL)
                assert select.select([fd], [], [], 5)[0], f"child {process.name} did not exit"
                return int(process.name)
            except FileNotFoundError:
                continue
            finally:
                os.close(fd)
        raise AssertionError(f"Manager {parent} has no child with argv {argv!r}")

    def kill_api(self) -> None:
        self._kill_supervised(self._api_argv())

    def kill_program_runner(self) -> None:
        # The Manager's stop milestones start while the kill is still being
        # confirmed; wait_for_runner_loss_exit reads them from here.
        self._runner_loss_log_offset = (self.root / "process-stack.log").stat().st_size
        self._killed_runner_pid = self._kill_supervised(self._program_runner_argv())

    def wait_for_runner_loss_exit(self) -> None:
        """OD-122 (1): the supervised runner's exit ends the application."""
        assert self.manager is not None
        with (self.root / "process-stack.log").open("rb") as log:
            log.seek(self._runner_loss_log_offset)
            wait_manager_exit(self.manager, log)
        assert self.manager.returncode == MANAGER_APPLICATION_PROCESS_EXITED
        end = json.loads((self.manager_run_root / "application-end.json").read_text("utf-8"))
        assert end["ended_by"] == "process_exit", end
        assert end["process"] == {
            "role": "program_runner",
            "pid": self._killed_runner_pid,
            "signal": signal.SIGKILL,
            "exit_status": None,
            "core_dumped": False,
        }, end
        with HeadlessHttpClient(self.base_url) as headless:
            with pytest.raises(HeadlessClientError) as unavailable:
                headless.program_runs(active_only=True, limit=1)
        assert unavailable.value.code == "headless_http_unavailable"

    def kill_manager(self) -> None:
        assert self.manager is not None
        self.manager.kill()
        self.manager.wait(timeout=5)
        self.manager = None

    def private_shutdown_manager(self) -> None:
        if self.manager is None or self.manager.poll() is not None:
            self.manager = None
            return
        request = b'{"api_version":"manyforge.manager_command.v6",' b'"command":"shutdown_runtime"}'
        already_failing = sys.exception() is not None
        with (self.root / "process-stack.log").open("rb") as log:
            log.seek(0, os.SEEK_END)
            try:
                with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as client:
                    client.settimeout(1.0)
                    client.connect(str(self.manager_run_root / "manager-command.sock"))
                    client.sendall(request)
                    # The Manager replies only after EndApplication. Keep the
                    # socket open while following progress through process exit.
                    wait_manager_exit(self.manager, log)
                    if b'"ok":true' not in client.recv(16 * 1024):
                        raise RuntimeError("Manager shutdown was rejected")
            except (OSError, RuntimeError):
                # The command channel may already be gone during cleanup.
                pass
            except subprocess.TimeoutExpired:
                if not already_failing:
                    raise
            finally:
                manager, self.manager = self.manager, None
                if manager.poll() is None:
                    manager.terminate()
                    try:
                        wait_manager_exit(manager, log)
                    except subprocess.TimeoutExpired:
                        manager.kill()
                        manager.wait(timeout=5)
                        if not already_failing:
                            raise

    @staticmethod
    def _terminate(process: subprocess.Popen[bytes]) -> None:
        if process.poll() is not None:
            return
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=5)

    def close(self, *, close_log: bool = True) -> None:
        try:
            if self.composer is not None:
                self._terminate(self.composer)
            self.composer = None
        finally:
            try:
                self.private_shutdown_manager()
            finally:
                # The Manager stops both supervised processes before exiting.
                for drain in self._log_drains:
                    drain.join(timeout=10.0)
                if close_log:
                    self.log.close()
                    # OD-644: the real execution host's context never started
                    # rclcpp's GraphListener (ros_managed_runtime_host.cpp).
                    log_text = (self.root / "process-stack.log").read_text(
                        encoding="utf-8", errors="replace")
                    assert "manyforge_fault code=ros_graph_listener_started" not in log_text


@contextmanager
def _stack(root: Path) -> Iterator[ProcessStack]:
    stack = ProcessStack(root)
    try:
        stack.start_manager()
        stack.start_api()
        stack.wait_complete(True)
        yield stack
    finally:
        stack.close()


@contextmanager
def _program_surface_stack(
    *, composer_fs_roots: tuple[Path, ...] | None = None,
) -> Iterator[ProcessStack]:
    # The Program engine connects to the execution host's engine socket at its
    # start: the Manager starts the host from the installed native package
    # (prepare_native_manager_fixture). POSIX socket paths are bounded:
    # pytest's tmp_path is too long for the host's sockets, so the root is short.
    metadata = json.loads(_required_path("MANYFORGE_MANAGER_APPLY_METADATA").read_text("utf-8"))
    with TemporaryDirectory(prefix="mf-surface-") as short_root:
        stack_root = Path(short_root) / "stack"
        stack_root.mkdir()
        stack = ProcessStack(
            stack_root,
            package_root=_required_path("MANYFORGE_MANAGER_APPLY_PACKAGE_ROOT"),
            cell_id=metadata["cell_id"], enable_program_runner=True,
            composer_fs_roots=composer_fs_roots,
        )
        failed = False
        try:
            stack.prepare_native_manager_fixture()
            stack.start_manager()
            stack.start_program_runner()
            stack.start_api()
            stack.wait_program_runner()
            yield stack
        except BaseException:
            failed = True
            raise
        finally:
            stack.close()
            # The stopped stack's logs and journals (the Manager's Apply
            # record with its whole error) outlive the temporary root, as the
            # managed cell's do.
            if failed:
                keep_failure_evidence(Path(short_root))


@contextmanager
def _assistant_stack(
    root: Path,
    *,
    package_root: Path | None = None,
    metadata_environment: str = "MANYFORGE_ASSISTANT_NATIVE_METADATA",
    package_environment: str = "MANYFORGE_ASSISTANT_NATIVE_PACKAGE_ROOT",
    startup_scenario: str | None = None,
) -> Iterator[ProcessStack]:
    selected_package_root = package_root or _required_path(package_environment)
    cell_id = json.loads(_required_path(metadata_environment).read_text("utf-8"))["cell_id"]
    retained_programs = sorted((selected_package_root / "programs" / "sha256").glob("*.json"))
    assert len(retained_programs) == 1
    stack = ProcessStack(
        root,
        package_root=selected_package_root,
        cell_id=cell_id,
        program_path=retained_programs[0],
        freshness_milliseconds=120000,
        enable_program_runner=True,
    )
    try:
        stack.prepare_native_manager_fixture(
            metadata_environment=metadata_environment,
            package_environment=package_environment,
        )
        # The synthetic process fixture was produced into one package tree,
        # whereas Headless owns Program and binding repositories under its
        # separate artifact root. Install those immutable fixture values into
        # that repository before any owner starts.
        # The activation root holds each prepared value's complete closure,
        # as the native preparer publishes it.
        for repository in ("programs", "program-bindings", "prepared-activations",
                           "catalog-artifacts", "raw-artifacts", "retained-bundles"):
            source = selected_package_root / repository
            if source.is_dir():
                shutil.copytree(source, stack.artifact_root / repository)
        assert stack.manager_package_root == stack.package_root
        stack.start_manager()
        stack.start_program_runner()
        initial = stack.start_api()
        stack.wait_program_runner()
        initial_admission = stack.wait_authoring_admission(expected_allowed=True)
        assert stack.fixture_metadata is not None
        metadata = stack.fixture_metadata
        environment_manifests = sorted(
            (selected_package_root / "build-manifests" / "node_environment").glob("*.json")
        )
        assert len(environment_manifests) == 1
        environment_digest = json.loads(
            environment_manifests[0].read_text(encoding="utf-8")
        )["environment_digest"]
        assert initial["status"]["active"]["retained_bundle_id"] == (
            metadata["predecessor_retained_bundle_id"]
        )
        with HeadlessHttpClient(stack.base_url, timeout_seconds=20.0) as client:
            fixture_program = json.loads(stack.program_path.read_text(encoding="utf-8"))
            # The fixture generator published real, reverified prepared
            # activations for each Scenario it serves; Manager admits only
            # stored values whose summary equals the request exactly.
            scenario_id = startup_scenario or "assistant_native_process_fixture"
            prepared_activation = dict(metadata["prepared_activations"][scenario_id])
            assert prepared_activation["program_revision"] == fixture_program["program_revision"]
            assert prepared_activation["node_environment_digest"] == environment_digest
            origin = PreparedScenarioOrigin.model_validate(prepared_activation["origin"])
            assert origin.scenario_id == scenario_id
            metadata["source_document_digest"] = origin.source_document_digest
            apply_body = {
                "request_key": _request_key(),
                "application_start_id": stack.application_start_id,
                "source_label": "assistant_native_process_test",
                "deployment_revision": metadata["physical_deployment_revision"],
                "expected_current": {
                    "graph_revision": metadata["predecessor_graph_revision"],
                    "retained_bundle_id": metadata["predecessor_retained_bundle_id"],
                },
                "reject_if_affected_busy": True,
                "apply_kind": "apply",
                "expected_admission_generation": initial_admission["admission_generation"],
                "prepared_activation": prepared_activation,
            }
            # This legacy process fixture supplies a synthetic, exact retained
            # Apply identity rather than using the authored-preparation owner.
            # Request its preview from Manager's private boundary; the public
            # Headless preview correctly requires a registered preparation.
            preview = _manager_client(stack.manager_run_root).preview_deployment_candidate(
                ManagerDeploymentCandidatePreviewRequest.model_validate({
                    "deployment_revision": apply_body["deployment_revision"],
                    "candidate_retained_bundle_id": prepared_activation["retained_bundle_id"],
                    "candidate_graph_revision": prepared_activation["graph_revision"],
                    "prepared_activation_id": prepared_activation["prepared_activation_id"],
                    "expected_current": apply_body["expected_current"],
                    "expected_admission_generation": apply_body["expected_admission_generation"],
                })
            )
            apply_result = client.manager_apply(
                {
                    **apply_body,
                    "candidate_receipt": preview["candidate_receipt"],
                    # The test caller explicitly accepts the previewed impact.
                    "accepted_impact_digest": preview["candidate_receipt"][
                        "impact_digest"
                    ],
                }
            )
            assert apply_result["ok"] is True
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            active = stack.wait_manager_source()["status"]["active"]
            if active["retained_bundle_id"] == metadata["physical_candidate_retained_bundle_id"]:
                break
            time.sleep(0.02)
        else:
            stack.log.flush()
            recent = (stack.root / "process-stack.log").read_text(
                encoding="utf-8", errors="replace"
            ).splitlines()[-20:]
            raise RuntimeError(
                "assistant-native physical Apply did not converge: " + " | ".join(recent)
            )
        admission = stack.wait_authoring_admission(expected_allowed=True)
        assert admission["authoring_allowed"] is True
        assert admission["admission_generation"] > 0
        assert (stack.execution_run_root / "execution-command.sock").is_socket()
        assert (stack.execution_run_root / "execution-observation.sock").is_socket()
        assert (stack.execution_run_root / "execution-component.sock").is_socket()
        stack.start_composer()
        stack.wait_composer()
        yield stack
    finally:
        stack.close()


def _composer_snapshot_stream(stack: ProcessStack, *, client_id: str):
    return composer_snapshot_stream(stack.composer_url, client_id=f"process-test.{client_id}")


def _composer_fence(
    snapshot: dict,
    *,
    application_start_id: str,
    request_id: str,
) -> dict:
    """A fenced Composer mutation: this start's ``A`` and one request key per
    request label (contract 1.4)."""

    workspace = snapshot["authoring_workspace"]
    admission = snapshot["authoring_admission"]
    return {
        "draftId": workspace["program_draft_id"],
        "expectedDraftRevision": workspace["program_draft_revision"],
        "expectedWorkspaceEpoch": workspace["workspace_epoch"],
        "expectedWorkspaceRevision": workspace["workspace_revision"],
        "expectedAdmissionGeneration": admission["admission_generation"],
        "applicationStartId": application_start_id,
        "requestKey": hashlib.sha256(request_id.encode("utf-8")).hexdigest()[:32],
    }


def _matching_composer_snapshot(next_snapshot: Callable[[], dict], draft: dict) -> dict:
    for _ in range(32):
        snapshot = next_snapshot()
        workspace = snapshot.get("authoring_workspace")
        if isinstance(workspace, dict) and (
            workspace.get("program_draft_id") == draft["draft_id"]
            and workspace.get("program_draft_revision") == draft["draft_revision"]
        ):
            return snapshot
    raise RuntimeError("Composer did not publish the exact current Draft snapshot")


def _matching_assistant_context(stack: ProcessStack) -> tuple[dict, dict]:
    # One context read projects node environment, source model and assistant
    # mode from one runtime snapshot, as Composer reads it for callbacks.
    deadline = time.monotonic() + 8.0
    while time.monotonic() < deadline:
        with HeadlessHttpClient(stack.base_url) as headless:
            try:
                context = headless.assistant_mode_context("composer-assistant")
            except HeadlessClientError as error:
                if error.code not in {
                    "assistant_mode_projection_invalid",
                    "assistant_mode_projection_unavailable",
                    "node_environment_projection_invalid",
                }:
                    raise
                time.sleep(0.01)
                continue
        return context, context["assistant_mode"]
    raise RuntimeError("Headless did not publish a coherent assistant context")


def _unavailable_candidate_preview(
    client: HeadlessHttpClient,
    manager_run_root: Path,
    admission_generation: int,
) -> dict:
    active = client.manager_status()["status"]["active"]
    # The private preview itself must reject a nonexistent candidate before
    # any public Apply can obtain a candidate receipt.
    return _manager_client(manager_run_root).preview_deployment_candidate(
        ManagerDeploymentCandidatePreviewRequest.model_validate({
            "deployment_revision": "sha256:" + "a" * 64,
            "candidate_retained_bundle_id": "sha256:" + "b" * 64,
            "candidate_graph_revision": "sha256:" + "c" * 64,
            "prepared_activation_id": "sha256:" + "f" * 64,
            "expected_current": {
                "graph_revision": active["graph_revision"],
                "retained_bundle_id": active["retained_bundle_id"],
            },
            "expected_admission_generation": admission_generation,
        })
    )


def _assistant_callback_body(
    *,
    draft: dict,
    workspace: dict,
    node_environment: dict,
    source_model: dict,
    assistant_mode: dict,
    scene_resource_id: str,
    request_id: str,
    admission_generation: int,
) -> dict:
    tool = next(
        row for row in assistant_mode["tools"] if row["tool_id"] == "scene_draft_add_object"
    )
    return {
        "assistantMode": "composer-assistant",
        "retainedBundleId": node_environment["retained_bundle_id"],
        "graphRevision": node_environment["graph_revision"],
        "nodeEnvironmentDigest": node_environment["environment_digest"],
        "nodeEnvironmentProjectionDigest": node_environment["source"]["source_content_digest"],
        "sourceModelProjectionDigest": source_model["source"]["source_content_digest"],
        "assistantProjectionDigest": assistant_mode["assistant_projection_digest"],
        "assistantModeProjectionDigest": assistant_mode["source"]["source_content_digest"],
        "catalogHash": assistant_mode["catalog_hash"],
        "requestedTools": [],
        "fieldPolicy": {},
        "inputSchemaHash": tool["input_schema_hash"],
        "draftId": draft["draft_id"],
        "expectedDraftRevision": draft["draft_revision"],
        "expectedWorkspaceEpoch": workspace["workspaceEpoch"],
        "expectedWorkspaceRevision": workspace["workspaceRevision"],
        "expectedAdmissionGeneration": admission_generation,
        "requestOwnerEpoch": "composer.process.epoch.1",
        "requestId": request_id,
        "sourceLabel": "assistant_process_test",
        "correlationId": "correlation.assistant.1",
        "arguments": {
            "scene_resource": {
                "scene_resource_id": scene_resource_id,
                "shape": {
                    "type": "box",
                    "box_dimensions_m": [0.1, 0.2, 0.3],
                },
                "pose": {
                    "frame_ref": {"kind": "cell_frame"},
                    "position_m": [0.0, 0.0, 0.0],
                    "orientation": {"xyzw": [0.0, 0.0, 0.0, 1.0]},
                },
            }
        },
    }


def _current_authoring_generation(client: HeadlessHttpClient) -> int:
    admission = client.authoring_admission()
    generation = admission.get("admission_generation")
    assert admission.get("authoring_allowed") is True
    assert type(generation) is int and generation >= 1
    return generation


def _plain_package_files(root: Path) -> dict[str, tuple[bytes, int, int]]:
    result: dict[str, tuple[bytes, int, int]] = {}
    for path in sorted(root.rglob("*")):
        if path.is_file() and not path.is_symlink():
            stat = path.stat()
            result[str(path.relative_to(root))] = (
                path.read_bytes(),
                stat.st_size,
                stat.st_mtime_ns,
            )
    return result


@contextmanager
def _read_only_tree(root: Path) -> Iterator[None]:
    modes: dict[Path, int] = {}
    paths = [root, *root.rglob("*")]
    for path in paths:
        if path.is_symlink():
            continue
        modes[path] = path.stat().st_mode & 0o777
        path.chmod(modes[path] & ~0o222)
    try:
        yield
    finally:
        for path, mode in reversed(list(modes.items())):
            if path.exists():
                path.chmod(mode)


def _owner_identity(runtime: dict, alarms: dict) -> tuple[object, ...]:
    return (
        runtime["application_start_id"],
        runtime["projection_generation"],
        alarms["generation"],
        alarms["state_revision"],
    )


def test_real_assistant_callback_uses_headless_source_facts_and_only_edits_draft(
    tmp_path: Path,
) -> None:
    with _assistant_stack(tmp_path) as stack:
        with (
            HeadlessHttpClient(stack.composer_url) as composer,
            HeadlessHttpClient(stack.base_url) as headless,
        ):
            source_context, assistant_mode = _matching_assistant_context(stack)
            node_environment = source_context["node_environment"]
            source_model = source_context["source_model"]
            draft = composer.request("GET", "/api/program/draft")
            manager_before = composer.manager_status()["status"]
            runtime_before = composer.runtime()
            package_before = _plain_package_files(stack.package_root)
            assert stack.fixture_metadata is not None
            active_bundle = stack.fixture_metadata["physical_candidate_retained_bundle_id"]
            active_graph = stack.fixture_metadata["physical_graph_revision"]

            # The UR10e + Robotiq 2F-140 example cell: one model per physical
            # component; the cell I/O and the assistant's AI model are model-free.
            assert {row["model_instance_id"] for row in source_model["occurrences"]} == {
                "ur10e_robot.model", "robotiq_2f_140.model"
            }
            assert {row["component_id"] for row in source_model["targets"]} == {
                "ur10e_robot", "robotiq_2f_140", "cell_io", "assistant_model"
            }
            assert node_environment["retained_bundle_id"] == active_bundle
            assert node_environment["graph_revision"] == active_graph
            assert source_model["retained_bundle_id"] == active_bundle
            assert source_model["graph_revision"] == active_graph
            assert assistant_mode["retained_bundle_id"] == active_bundle
            assert assistant_mode["graph_revision"] == active_graph
            assert manager_before["active"]["retained_bundle_id"] == active_bundle
            assert manager_before["active"]["graph_revision"] == active_graph
            # The example's `assistant_scene_authoring` profile: this test uses
            # these two of its tools.
            assert {"program_read", "scene_draft_add_object"} <= {
                row["tool_id"] for row in assistant_mode["tools"]
            }

            # A refreshed owner projection or admission generation changes the
            # exact payload, so every new attempt needs a new idempotency key.
            for attempt in range(8):
                source_context, assistant_mode = _matching_assistant_context(stack)
                node_environment = source_context["node_environment"]
                source_model = source_context["source_model"]
                accepted_body = _assistant_callback_body(
                    draft=draft,
                    workspace=composer.request("GET", "/api/program/workspace")["authoringWorkspace"],
                    node_environment=node_environment,
                    source_model=source_model,
                    assistant_mode=assistant_mode,
                    scene_resource_id="assistant_workpiece",
                    request_id=f"assistant.process.accepted.{attempt}",
                    admission_generation=_current_authoring_generation(headless),
                )
                assert {
                    "clientId",
                    "snapshotReceiverEpoch",
                    "snapshotSequence",
                }.isdisjoint(accepted_body)
                try:
                    accepted = composer.request(
                        "POST",
                        "/api/assistant/bridge/tools/scene_draft_add_object",
                        body=accepted_body,
                    )
                    break
                except HeadlessClientError as error:
                    if (
                        error.code
                        not in {
                            "assistant_callback_context_stale",
                            "assistant_mode_projection_invalid",
                            "node_environment_projection_invalid",
                            "source_model_projection_invalid",
                            "stale_generation",
                        }
                        or attempt == 7
                    ):
                        raise
            assert accepted["success"] is True
            assert accepted["draftMutated"] is True
            # A Draft edit takes no Kernel claim: the generation is echoed.
            assert (
                accepted["nextAdmissionGeneration"] == accepted_body["expectedAdmissionGeneration"]
            )

            after_accepted = composer.request("GET", "/api/program/draft")
            assert after_accepted["draft_revision"] == draft["draft_revision"] + 1
            assert after_accepted["saved"] is False
            assert after_accepted["applied"] is False
            assert "assistant_workpiece" in {
                row["scene_resource_id"] for row in after_accepted["program"]["scene"]
            }
            for attempt in range(8):
                stale_context, stale_mode = _matching_assistant_context(stack)
                stale_identity = _assistant_callback_body(
                    draft=after_accepted,
                    workspace=composer.request("GET", "/api/program/workspace")["authoringWorkspace"],
                    node_environment=stale_context["node_environment"],
                    source_model=stale_context["source_model"],
                    assistant_mode=stale_mode,
                    scene_resource_id="stale_identity_object",
                    request_id=f"assistant.process.stale-identity.{attempt}",
                    admission_generation=_current_authoring_generation(headless),
                )
                stale_identity["catalogHash"] = "sha256:" + "0" * 64
                with pytest.raises(HeadlessClientError) as stale:
                    composer.request(
                        "POST",
                        "/api/assistant/bridge/tools/scene_draft_add_object",
                        body=stale_identity,
                    )
                if stale.value.code == "assistant_callback_context_stale":
                    break
                if (
                    stale.value.code
                    not in {
                        "assistant_mode_projection_invalid",
                        "node_environment_projection_invalid",
                        "source_model_projection_invalid",
                        "stale_generation",
                    }
                    or attempt == 7
                ):
                    raise stale.value
            assert stale.value.code == "assistant_callback_context_stale"

            for attempt in range(8):
                invalid_context, invalid_mode = _matching_assistant_context(stack)
                invalid_edit = _assistant_callback_body(
                    draft=after_accepted,
                    workspace=composer.request("GET", "/api/program/workspace")["authoringWorkspace"],
                    node_environment=invalid_context["node_environment"],
                    source_model=invalid_context["source_model"],
                    assistant_mode=invalid_mode,
                    scene_resource_id="invalid_edit_object",
                    request_id=f"assistant.process.invalid-edit.{attempt}",
                    admission_generation=_current_authoring_generation(headless),
                )
                resource = invalid_edit["arguments"]["scene_resource"]
                resource["objectId"] = resource.pop("scene_resource_id")
                try:
                    rejected = composer.request(
                        "POST",
                        "/api/assistant/bridge/tools/scene_draft_add_object",
                        body=invalid_edit,
                    )
                    break
                except HeadlessClientError as error:
                    if (
                        error.code
                        not in {
                            "assistant_mode_projection_invalid",
                            "node_environment_projection_invalid",
                            "source_model_projection_invalid",
                            "stale_generation",
                        }
                        or attempt == 7
                    ):
                        raise
            assert rejected["success"] is False
            assert rejected["draftMutated"] is False
            assert (
                rejected["nextAdmissionGeneration"] == invalid_edit["expectedAdmissionGeneration"]
            )
            assert rejected["result"]["kind"] == "validation_error"
            assert composer.request("GET", "/api/program/draft") == after_accepted

            callback_latencies_s: list[float] = []
            for index in range(12):
                for attempt in range(8):
                    read_context, read_mode = _matching_assistant_context(stack)
                    program_read = next(
                        row for row in read_mode["tools"] if row["tool_id"] == "program_read"
                    )
                    read_body = _assistant_callback_body(
                        draft=after_accepted,
                        workspace=composer.request("GET", "/api/program/workspace")["authoringWorkspace"],
                        node_environment=read_context["node_environment"],
                        source_model=read_context["source_model"],
                        assistant_mode=read_mode,
                        scene_resource_id="unused_for_program_read",
                        request_id=f"assistant.process.read.{index}.{attempt}",
                        admission_generation=_current_authoring_generation(headless),
                    )
                    read_body["inputSchemaHash"] = program_read["input_schema_hash"]
                    read_body["arguments"] = {}
                    started = time.perf_counter()
                    try:
                        read_result = composer.request(
                            "POST",
                            "/api/assistant/bridge/tools/program_read",
                            body=read_body,
                        )
                        callback_latencies_s.append(time.perf_counter() - started)
                        break
                    except HeadlessClientError as error:
                        if (
                            error.code
                            not in {
                                "assistant_callback_context_stale",
                                "assistant_mode_projection_invalid",
                                "node_environment_projection_invalid",
                                "source_model_projection_invalid",
                                "stale_generation",
                            }
                            or attempt == 7
                        ):
                            raise
                assert read_result["success"] is True
                assert read_result["draftMutated"] is False
                assert (
                    read_result["nextAdmissionGeneration"]
                    == read_body["expectedAdmissionGeneration"]
                )
            assert max(callback_latencies_s) < 0.5, callback_latencies_s

        stack.kill_composer()
        stack.start_composer()
        stack.wait_composer()
        with (
            HeadlessHttpClient(stack.composer_url) as replacement,
            HeadlessHttpClient(stack.base_url) as headless,
        ):
            replacement_draft = replacement.request("GET", "/api/program/draft")
            assert replacement_draft["draft_id"] != after_accepted["draft_id"]
            assert "assistant_workpiece" not in {
                row["scene_resource_id"]
                for row in replacement_draft["program"].get("scene", [])
            }

            # The bridge's callback timeout: a committed edit also runs the
            # reference validation, which a fresh Composer prepares cold.
            def invoke(body: dict) -> tuple[str, str]:
                try:
                    with HeadlessHttpClient(stack.composer_url, timeout_seconds=10.0) as client:
                        result = client.request(
                            "POST",
                            "/api/assistant/bridge/tools/scene_draft_add_object",
                            body=body,
                        )
                    return ("accepted", str(result["result"]["draftRevision"]))
                except HeadlessClientError as error:
                    return ("rejected", error.code)

            replacement_context, replacement_mode = _matching_assistant_context(stack)
            concurrent_generation = _current_authoring_generation(headless)
            concurrent_bodies = [
                _assistant_callback_body(
                    draft=replacement_draft,
                    workspace=replacement.request("GET", "/api/program/workspace")["authoringWorkspace"],
                    node_environment=replacement_context["node_environment"],
                    source_model=replacement_context["source_model"],
                    assistant_mode=replacement_mode,
                    scene_resource_id=f"concurrent_object_{index}",
                    request_id=f"assistant.process.concurrent.{index}",
                    admission_generation=concurrent_generation,
                )
                for index in range(2)
            ]
            with ThreadPoolExecutor(max_workers=2) as executor:
                concurrent_results = list(executor.map(invoke, concurrent_bodies))
        accepted_count = sum(kind == "accepted" for kind, _detail in concurrent_results)
        assert accepted_count <= 1
        assert all(
            detail
            in {
                "assistant_callback_context_stale",
                "assistant_mode_projection_invalid",
                "authoring_not_ready",
                "composer_authoring_recovery_blocked",
                "composer_draft_revision_stale",
                "node_environment_projection_invalid",
                "source_model_projection_invalid",
                "stale_generation",
            }
            for kind, detail in concurrent_results
            if kind == "rejected"
        ), concurrent_results
        assert (
            len([detail for kind, detail in concurrent_results if kind == "rejected"])
            == 2 - accepted_count
        )

        with HeadlessHttpClient(stack.composer_url) as composer:
            final_draft = composer.request("GET", "/api/program/draft")
            concurrent_ids = {
                row["scene_resource_id"]
                for row in final_draft["program"].get("scene", [])
                if row["scene_resource_id"].startswith("concurrent_object_")
            }
            assert len(concurrent_ids) == accepted_count
            assert final_draft["draft_revision"] == (
                replacement_draft["draft_revision"] + accepted_count
            )
            assert final_draft["saved"] is False
            assert final_draft["applied"] is False
            assert composer.manager_status()["status"]["active"] == manager_before["active"]
            runtime_after = composer.runtime()
            assert (
                runtime_after["active_retained_bundle_id"]
                == runtime_before["active_retained_bundle_id"]
            )
            assert runtime_after["active_graph_revision"] == runtime_before["active_graph_revision"]
            assert _plain_package_files(stack.package_root) == package_before


def test_program_runner_headless_and_composer_are_independent_processes() -> None:
    with _program_surface_stack() as stack:
        with HeadlessHttpClient(stack.base_url) as headless:
            manager_before = headless.manager_status()["status"]["active"]
            initial = headless.program_runs(active_only=True, limit=1)

        stack.start_composer()
        stack.wait_composer()
        with HeadlessHttpClient(stack.composer_url) as composer:
            through_composer = composer.program_runs(active_only=True, limit=1)
        assert through_composer == initial

        stack.kill_composer()
        with HeadlessHttpClient(stack.base_url) as headless:
            after_composer_loss = headless.program_runs(
                active_only=True,
                limit=1,
            )
            manager_after = headless.manager_status()["status"]["active"]
        assert after_composer_loss == initial
        assert manager_after == manager_before

        stack.kill_program_runner()
        stack.wait_for_runner_loss_exit()


def test_manager_api_cli_and_replacements_preserve_headless_owners(
    tmp_path: Path,
) -> None:
    with _stack(tmp_path) as stack:
        with HeadlessHttpClient(stack.base_url) as client:
            with pytest.raises(HeadlessClientError) as unavailable:
                client.program_runs(active_only=True, limit=1)
            assert unavailable.value.code == "program_runner_unavailable"
            runtime_before_composer = client.runtime()
            alarms_before_composer = client.alarms(limit=128)
            owner_identity = _owner_identity(
                runtime_before_composer,
                alarms_before_composer,
            )
            status = client.manager_status()
            assert status["status"]["manager_ready"] is True
            environment = client.node_environment()
            assert environment["retained_bundle_id"] == (
                status["status"]["active"]["retained_bundle_id"]
            )
            assert environment["graph_revision"] == (status["status"]["active"]["graph_revision"])
            assert environment["manifest"]["environment_digest"] == (
                environment["environment_digest"]
            )
            assert environment["catalog"]["catalog_digest"] == (environment["catalog_digest"])
            assert environment["availability"]["execution_available"] is False
            assert client.manager_graph()["cell_graph"]["cell_id"] == ("canonical_empty_cell")
            assert client.manager_diff()["converged"] is True
            assert client.scene()["scene_runtime"]["payload"]["state"]["state"] == ("open")

            unavailable = _unavailable_candidate_preview(
                client, stack.manager_run_root, 1
            )
            assert unavailable["ok"] is False
            assert unavailable["error"]["code"] == "deployment_candidate_rejected"

        stack.start_composer()
        assert stack.wait_composer()["application_start_id"] == owner_identity[0]
        with HeadlessHttpClient(stack.composer_url) as composer:
            assert composer.manager_graph()["cell_graph"]["cell_id"] == ("canonical_empty_cell")
            assert (
                _owner_identity(
                    composer.runtime(),
                    composer.alarms(limit=128),
                )
                == owner_identity
            )
            assert composer.node_environment()["environment_digest"] == (
                environment["environment_digest"]
            )
            assert (
                composer.request("GET", "/api/catalog")["environmentDigest"]
                == environment["environment_digest"]
            )
            assert (
                composer.request("GET", "/api/nodes/environment")["active"]["retainedBundleId"]
                == environment["retained_bundle_id"]
            )

        stack.kill_composer()
        with HeadlessHttpClient(stack.base_url) as client:
            assert (
                _owner_identity(
                    client.runtime(),
                    client.alarms(limit=128),
                )
                == owner_identity
            )

        stack.start_composer()
        stack.wait_composer()
        with HeadlessHttpClient(stack.composer_url) as replacement_composer:
            assert (
                _owner_identity(
                    replacement_composer.runtime(),
                    replacement_composer.alarms(limit=128),
                )
                == owner_identity
            )

        cli_reads = {
            "health": "manyforge.headless_health.v1",
            "manager-graph": "manyforge.manager_graph_projection.v2",
            "node-environment": "manyforge.node_environment_projection.v4",
            "source-model": "manyforge.source_model_projection.v4",
            "scene": "manyforge.scene_projection.v2",
            "alarms": "manyforge.operator_alarm_snapshot.v3",
            "history": "manyforge.historian_summary_page.v3",
        }
        cli_payloads: dict[str, dict] = {}
        for cli_operation, expected_schema in cli_reads.items():
            command = subprocess.run(
                [
                    sys.executable,
                    "-m",
                    "manyforge_headless_api",
                    cli_operation,
                    "--url",
                    stack.base_url,
                ],
                check=False,
                capture_output=True,
                text=True,
                timeout=5,
                env=os.environ.copy(),
            )
            assert command.returncode == 0, command.stderr
            payload = json.loads(command.stdout)
            assert payload["schema_version"] == expected_schema
            cli_payloads[cli_operation] = payload
        assert cli_payloads["manager-graph"]["graph_revision"]
        assert cli_payloads["node-environment"]["environment_digest"] == (
            environment["environment_digest"]
        )

        # The Manager kill, restart and stale-epoch preview are gone with
        # Manager epoch replacement (BS 0, 5.1; OD-122 (1)): a Manager loss
        # ends the application.


def test_manager_robotiq_position_cell_has_no_motion_target_and_refuses_disabled_command() -> None:
    from tempfile import TemporaryDirectory
    from typing import Any
    import math
    import sqlite3

    from manyforge_headless_api.cell_admission import CellAdmissionClient
    from manyforge_headless_api.process_tests.host_probe import HostProbe
    from manyforge_headless_api.models import OperationIntentRequest
    from manyforge_headless_api.process_tests.test_managed_execution_path import (
        TERMINAL_STATES, _direct_control_gripper_operation,
        _status_target, _status_observation,
    )

    package = _required_path("MANYFORGE_ROBOTIQ_POSITION_PACKAGE_ROOT")
    metadata = json.loads(_required_path("MANYFORGE_ROBOTIQ_POSITION_METADATA").read_text("utf-8"))
    bundle = json.loads((package / "retained-bundles" / "sha256" /
        (metadata["physical_candidate_retained_bundle_id"].removeprefix("sha256:") +
         ".json")).read_text("utf-8"))
    assert bundle["retained_bundle_id"] == metadata["physical_candidate_retained_bundle_id"]
    graph = bundle["cell_graph"]
    assert graph["graph_revision"] == metadata["physical_graph_revision"]
    assert len(graph["controllable_components"]) == 1
    bindings = {row["capability_id"]: row for row in graph["control_bindings"]}
    assert len(bindings) == len(graph["control_bindings"])
    assert set(bindings) == {"tool.gripper.command", "tool.gripper.feedback"}
    command_binding = bindings["tool.gripper.command"]
    feedback_binding = bindings["tool.gripper.feedback"]
    alias_identity_fields = {"control_binding_id", "control_binding_revision",
                             "capability_id", "capability_definition_revision"}
    assert {key: value for key, value in command_binding.items()
            if key not in alias_identity_fields} == {
        key: value for key, value in feedback_binding.items()
        if key not in alias_identity_fields
    }
    assert len(command_binding["resource_bindings"]) == 1
    component_id = command_binding["controllable_component_id"]
    expected_domain_ids = sorted({row["control_domain_id"] for row in bindings.values()})
    assert expected_domain_ids == sorted(row["control_domain_id"] for row in graph["control_domains"])
    assert len(graph["runtime_units"]) == 1
    configuration = graph["runtime_units"][0]["configuration"]
    # The model's `lanes.mock` row travels verbatim as `lane_row`; the tool's
    # launched description lives there and the target binds its joint by resource.
    [controller_profile] = configuration["controller_profiles"]
    assert "<robot" in controller_profile["description"]
    assert {key: value for key, value in controller_profile.items()
            if key not in {"lane_row", "description"}} == {
        "controllable_component_id": component_id, "frame_prefix": "", "lane": "mock",
        "model_family_id": controller_profile["model_family_id"],
    }
    assert configuration["initial_joint_positions_rad"] == []
    assert configuration["motion_target_limits"] == []
    assert len(configuration["gripper_target_configurations"]) == 1
    authored_target = configuration["gripper_target_configurations"][0]
    assert authored_target["controllable_component_id"] == component_id
    assert authored_target["command_target_id"] == command_binding["command_target_id"]
    assert authored_target["actuation_kind"] == "position_commanded"
    assert authored_target["output_mode"] == "commanded"
    assert [(row["stream_id"], row["budget_ns"])
            for row in configuration["component_streams"]
            if row["controllable_component_id"] == component_id] == [
        ("gripper_feedback", 1000000000),
        ("measured_joints", 250000000),
    ]

    def position_target(snapshot: dict[str, Any]) -> dict[str, Any]:
        assert snapshot["control_state"]["runtime_scale_control"] is None
        assert snapshot["identity"]["retained_bundle_id"] == metadata["physical_candidate_retained_bundle_id"]
        assert snapshot["identity"]["graph_revision"] == metadata["physical_graph_revision"]
        components = snapshot["targets"]["components"]
        assert len(components) == 1
        component = components[0]
        assert component["controllable_component_id"] == command_binding["controllable_component_id"]
        rows = component["targets"]
        targets = {row["operation_capability_id"]: row for row in rows}
        assert len(targets) == len(rows)
        assert set(targets) == {"tool.gripper.command", "tool.gripper.feedback"}
        target = targets["tool.gripper.command"]
        feedback = targets["tool.gripper.feedback"]
        assert target["presentation"] == "gripper" and target["command"] is not None
        assert feedback["presentation"] == "unsupported" and feedback["command"] is None
        assert target["command_target_id"] == feedback["command_target_id"] == (
            command_binding["command_target_id"]
        )
        assert _status_target(snapshot, presentation="gripper") == (component, target)
        # Raw target inventory retains the feedback alias; the sole numeric
        # observation still belongs to the actual direct command channel.
        assert [(row["controllable_component_id"], row["command_target_id"],
                 row["operation_capability_id"])
                for row in snapshot["control_state"]["observed_targets"]] == [
            (component["controllable_component_id"], target["command_target_id"],
             "tool.gripper.command")
        ]
        descriptor = target["command"]["target_descriptor"]
        resource = target["command"]["resource"]
        path = descriptor["contracts"]["control_path"]
        assert all(path[key] == command_binding[key] for key in path)
        assert descriptor["schema_version"] == (
            "manyforge.manual_control_gripper_descriptor.v5"
        )
        assert descriptor["target"] == {
            "component_id": component["controllable_component_id"],
            "command_target_id": target["command_target_id"],
        }
        assert descriptor["actuation_kind"] == "position_commanded"
        assert descriptor["output_mode"] == "commanded"
        assert descriptor["completion_policy"] == "goal_fenced_target_reached"
        assert descriptor["grasp_confirmation_policy"] == "binding_feedback_required"
        assert descriptor["command_duration_s"] == pytest.approx(
            authored_target["command_duration_s"]
        )
        assert descriptor["controllable_component_id"] == (
            component["controllable_component_id"]
        )
        assert descriptor["command_target_id"] == target["command_target_id"]
        for key in ("source_coordinate_name", "coordinate_kind", "min_position", "max_position"):
            assert descriptor[key] == resource[key]
        assert descriptor["source_coordinate_name"] == "robotiq_85_left_knuckle_joint"
        assert descriptor["coordinate_kind"] == "angular_rad"
        assert descriptor["min_position"] == pytest.approx(0.0)
        assert descriptor["max_position"] == pytest.approx(0.8)
        observed = _status_observation(snapshot, presentation="gripper")
        assert observed["kind"] == "coordinate"
        assert observed["complete"] is True
        assert observed["source_coordinate_name"] == descriptor["source_coordinate_name"]
        assert observed["source_epoch"] and not observed["source_epoch"].startswith("render.")
        assert type(observed["sequence"]) is int and observed["sequence"] > 0
        assert observed["position"]["kind"] == "angular_rad"
        assert math.isfinite(observed["position"]["value_rad"])
        return target

    def preset_position(target: dict[str, Any], reference: str) -> float:
        descriptor = target["command"]["target_descriptor"]
        presets = [preset for preset in descriptor["named_presets"]
                   if preset["name"] == descriptor[reference]]
        assert len(presets) == 1
        position = presets[0]["master_position"]
        assert math.isfinite(position)
        assert descriptor["min_position"] <= position <= descriptor["max_position"]
        return position

    def opposite_position(snapshot: dict[str, Any], target: dict[str, Any]) -> float:
        observed = _status_observation(snapshot, presentation="gripper")
        candidates = [preset_position(target, key)
                      for key in ("open_state_ref", "closed_state_ref")]
        assert candidates[0] != candidates[1]
        return max(candidates, key=lambda value: abs(value - observed["position"]["value_rad"]))

    def observed_reached(before: dict[str, Any], goal: float) -> None:
        initial = _status_observation(before, presentation="gripper")
        deadline = time.monotonic() + 5.0
        while True:
            current = client.diagnostics()["status"]
            position_target(current)
            assert current["identity"] == before["identity"]
            observed = _status_observation(current, presentation="gripper")
            assert observed["source_epoch"] == initial["source_epoch"]
            if (observed["sequence"] > initial["sequence"] and
                    observed["position"]["value_rad"] == pytest.approx(goal)):
                return
            assert time.monotonic() < deadline, current
            time.sleep(0.005)

    def completed_and_retired(
        operation_id: int, allowed_states: frozenset[str] | set[str] = frozenset({"completed"}),
    ) -> dict[str, Any]:
        deadline = time.monotonic() + 5.0
        first_terminal = None
        while True:
            projection = client.read(operation_id)
            operation = projection["operation"]
            assert operation["participants"][0]["resources"]
            if operation["state"] in TERMINAL_STATES:
                if first_terminal is None:
                    first_terminal = operation["state"]
                assert operation["state"] == first_terminal, projection
                assert first_terminal in allowed_states, projection
            else:
                # The real command can finish before its first read. Never
                # invent an Executing window or physical feedback evidence.
                assert projection["resident"] is True, projection
            if projection["resident"] is False:
                break
            assert time.monotonic() < deadline, projection
            time.sleep(0.005)
        # A completed operation is retired by the Kernel itself (OD-450).
        expected_control = "reset" if operation["state"] == "stopped" else "acknowledge_completed"
        assert projection["last_control"]["control"] == expected_control
        assert projection["last_control"]["operation_id"] == operation_id
        assert operation["operation_revision"] == projection["last_control"][
            "operation_revision_after_acceptance"
        ]
        # The bounded journal coalesces earlier state observations. Its control
        # acceptance captures the already clean terminal state and exact CAS;
        # a separate retained terminal row is not required before Reset/ACK.
        # The journal writer writes the rows shortly after the actions.
        deadline = time.monotonic() + 5.0
        while True:
            with sqlite3.connect(state_root / "operation-journal.sqlite3") as database:
                records = [json.loads(row[0]) for row in database.execute(
                    "SELECT payload_json FROM journal_records "
                    "WHERE operation_id=? ORDER BY sequence", (operation_id,),
                )]
            if any(record.get("record_kind") == "control_accepted" for record in records):
                break
            assert time.monotonic() < deadline, records
            time.sleep(0.005)
        admissions = [(index, record) for index, record in enumerate(records)
                      if record.get("record_kind") == "operation_accepted"]
        controls = [(index, record) for index, record in enumerate(records)
                    if record.get("record_kind") == "control_accepted"]
        assert len(admissions) == len(controls) == 1
        admission_index, admission = admissions[0]
        control_index, control = controls[0]
        assert admission_index < control_index
        accepted_state = admission["operation_state"]
        terminal_state = control["operation_state"]
        assert first_terminal == terminal_state["state"] == operation["state"]
        assert terminal_state["state"] in allowed_states
        assert terminal_state["operation_id"] == operation_id
        assert int(terminal_state["journal_capture_order"]) > int(
            accepted_state["journal_capture_order"]
        )
        intent = control["intent"]
        context = intent["request_context"]
        assert context["source_label"] == "kernel.manual_settlement"
        # A Kernel-internal key: class 1, minter 3 (contract 1.4).
        assert set(context) == {"request_key", "source_label"}
        assert context["request_key"][:16] == "40" + "00000000000003"
        assert intent["operation_id"] == operation_id
        assert intent["request_attribution"]["transport"] == "internal"
        accepted = control["result"]
        assert accepted["request_key"] == context["request_key"]
        assert accepted["replay_status"] == "accepted_new"
        assert accepted["control"] == expected_control
        assert accepted["operation_id"] == operation_id
        assert accepted["accepted_against_revision"] == intent["expected_operation_revision"]
        assert accepted["operation_revision_after_acceptance"] == (
            accepted["accepted_against_revision"] + 1
        )
        assert terminal_state["operation_revision"] == operation["operation_revision"] == (
            accepted["operation_revision_after_acceptance"]
        )
        assert terminal_state["updated_at_ns"] == accepted["accepted_at_ns"]
        assert accepted == projection["last_control"]
        identity_fields = (
            "participant_id", "command_id",
            "controllable_component_id", "command_target_id", "capability_id",
            "control_domain_id", "control_domain_revision", "control_binding_id",
            "control_binding_revision", "capability_provider_binding_id",
            "capability_provider_binding_revision", "payload_kind", "resources",
        )
        assert len(accepted_state["participants"]) == len(operation["participants"]) == 1
        owner = accepted_state["participants"][0]
        assert owner["resources"] == [row["resource_id"]
                                      for row in command_binding["resource_bindings"]]
        for key in ("controllable_component_id", "command_target_id", "control_domain_id",
                    "control_binding_id", "control_binding_revision"):
            assert owner[key] == command_binding[key]
        assert owner["capability_id"] == command_binding["capability_id"]
        for record in records:
            if "operation_state" not in record:
                continue
            state = record["operation_state"]
            assert state["operation_id"] == operation_id
            for key in ("program_binding_id", "program_run_id"):
                assert state[key] == accepted_state[key] == operation[key]
            assert len(state["participants"]) == 1
            assert all(state["participants"][0][key] == owner[key] for key in identity_fields)
            if state["state"] in TERMINAL_STATES:
                assert state["state"] == first_terminal
        assert all(operation["participants"][0][key] == owner[key] for key in identity_fields)
        assert len(terminal_state["participants"]) == 1
        assert terminal_state["participants"][0]["state"] == first_terminal
        assert terminal_state["participants"][0]["terminal_error"] is None
        assert operation["participants"][0]["terminal_error"] is None
        assert CellAdmissionClient(run_root).get()["authoring_allowed"] is True
        return projection

    def component_state() -> dict[str, Any]:
        model = HostProbe(run_root).component_model()
        (state,) = [row for row in model["component_states"]
                    if row["component_id"] == component_id]
        return state

    def lifecycle(action: str, _request_id: str) -> dict[str, Any]:
        """One component action; its result is `last_action`."""
        previous = component_state().get("last_action")
        accepted = HostProbe(run_root).component_action(component_id, action)
        assert accepted["ok"] is True, accepted
        deadline = time.monotonic() + 10.0
        while True:
            current = component_state()
            last = current.get("last_action")
            if "action" not in current and last is not None and last != previous:
                assert last["action"] == action and last["outcome"] == "succeeded", current
                return current
            assert time.monotonic() < deadline, current
            time.sleep(0.01)

    # Reuse the existing Manager fixture's private preview/public Apply,
    # Program Runner liveness, immutable artifacts and normal ProcessStack owner.
    with TemporaryDirectory(prefix="mf-robotiq-") as temporary:
        owner_root = Path(temporary)
        try:
            with _assistant_stack(
                owner_root, package_root=package,
                metadata_environment="MANYFORGE_ROBOTIQ_POSITION_METADATA",
                package_environment="MANYFORGE_ROBOTIQ_POSITION_PACKAGE_ROOT",
                startup_scenario="program_apply_fixture",
            ) as stack:
                assert stack.fixture_metadata is not None
                assert all(stack.fixture_metadata[key] == value for key, value in metadata.items())
                state_root, run_root = stack.execution_state_root, stack.execution_run_root
                client = HostProbe(run_root, timeout_seconds=2.0)
                lifecycle("prepare", "robotiq.initial.prepare")
                lifecycle("enable", "robotiq.initial.enable")
                status = client.diagnostics()["status"]
                target = position_target(status)
                goal = opposite_position(status, target)
                request = OperationIntentRequest.model_validate(
                    _direct_control_gripper_operation(
                        status, label="gripper-only.command", position=goal
                    )
                )
                before_preview_events = client.events(0)["events"]
                preview = client.preview_capability_command(request, trusted_principal_id=None)
                assert preview["ok"] is True, preview
                receipt = preview["preview_receipt"]
                assert receipt["commit_eligible"] is True
                assert receipt["target_position"] == pytest.approx(goal)
                assert receipt["program_binding_id"] == target["command"]["manual_control"][
                    "program_binding_id"
                ]
                assert receipt["request_key"] == request.request_context.request_key
                assert receipt["source_coordinate_name"] == target["command"]["resource"][
                    "source_coordinate_name"
                ]
                assert receipt["coordinate_kind"] == target["command"]["resource"]["coordinate_kind"]
                assert client.events(0)["events"] == before_preview_events
                after_preview = client.diagnostics()["status"]
                assert after_preview["identity"] == status["identity"]
                assert position_target(after_preview)["command"] == target["command"]
                initial_observed = _status_observation(status, presentation="gripper")
                preview_observed = _status_observation(after_preview, presentation="gripper")
                assert preview_observed["source_epoch"] == initial_observed["source_epoch"]
                assert preview_observed["position"] == initial_observed["position"]
                assert after_preview["control_state"]["manual_operations"] == status[
                    "control_state"
                ]["manual_operations"]
                accepted = client.submit(request, trusted_principal_id=None)
                assert accepted["ok"] is True, accepted
                completed_and_retired(accepted["accepted"]["operation_id"])
                observed_reached(status, goal)

                # Addressed Position Stop uses this exact known operation. A natural
                # completion race is not in-flight Stop proof or a cell-wide FullStop.
                current = client.diagnostics()["status"]
                target = position_target(current)
                stop_intent = _direct_control_gripper_operation(
                    current, label="gripper-only.stop-command",
                    position=opposite_position(current, target),
                )
                stop_intent["participants"][0]["payload"]["caller_options"][0]["value_s"] = 2.0
                started = client.submit(
                    OperationIntentRequest.model_validate(stop_intent), trusted_principal_id=None,
                )
                assert started["ok"] is True, started
                before_stop = client.read(started["accepted"]["operation_id"])
                assert before_stop["operation"]["state"] not in TERMINAL_STATES or (
                    before_stop["operation"]["state"] == "completed"
                ), before_stop
                # Only supervised Headless owns the urgent Stop link.
                with HeadlessHttpClient(stack.base_url, timeout_seconds=2.0) as headless:
                    stopped = headless.stop_operations({
                        "application_start_id": stack.application_start_id,
                        "request_context": {
                            "request_key": _request_key(),
                            "source_label": "native-gripper-only-test",
                        },
                        "operations": [{
                            "operation_id": started["accepted"]["operation_id"],
                            "expected_operation_revision": before_stop["operation"]["operation_revision"],
                        }],
                    })
                assert stopped["ok"] is True, stopped
                accepted_stop = stopped["accepted"]
                event_id = accepted_stop["event_id"]
                # An operation Stop of a known operation is never widened; a
                # natural completion race leaves it with no effect.
                assert accepted_stop["requested"] == "operation", stopped
                assert accepted_stop["applied"] == "operation", stopped
                assert accepted_stop["widen_reason"] == "none", stopped
                deadline = time.monotonic() + 3.0
                while True:
                    after_stop = client.diagnostics()["status"]
                    stop_action = after_stop["control_state"]["cell_stop_action"]
                    terminal = stop_action["last_completed"]
                    if terminal is not None and terminal["event_id"] == event_id:
                        break
                    assert time.monotonic() < deadline, after_stop
                    time.sleep(0.005)
                assert stop_action["last_event_id"] >= event_id
                assert terminal["applied"] == "operation"
                assert terminal["result"] in {"stopped", "no_effect"}, terminal
                assert terminal["escalated"] is False
                stop_operation_id = started["accepted"]["operation_id"]
                settled = completed_and_retired(stop_operation_id, {"stopped", "completed"})
                if settled["operation"]["state"] == "stopped":
                    assert terminal["result"] == "stopped", terminal
                    assert settled["operation"]["stop_event_id"] == event_id
                    # Core's existing clean manual settlement owns the normal Reset.
                    assert settled["last_control"]["control"] == "reset"
                else:
                    observed_reached(current, stop_intent["participants"][0]["payload"][
                        "command_value"
                    ]["position"]["value_rad"])
                    assert settled["last_control"]["control"] == "acknowledge_completed"

                # A real Stopped Position command has now completed normal Reset and
                # retirement. A naturally Completed command is retired by the Kernel.
                after_stop = client.diagnostics()["status"]
                target = position_target(after_stop)
                continued_goal = opposite_position(after_stop, target)
                continued = client.submit(
                    OperationIntentRequest.model_validate(_direct_control_gripper_operation(
                        after_stop, label="gripper-only.command-after-stop",
                        position=continued_goal,
                    )), trusted_principal_id=None,
                )
                assert continued["ok"] is True, continued
                completed_and_retired(continued["accepted"]["operation_id"])
                observed_reached(after_stop, continued_goal)

                disabled = lifecycle(
                    "disable", "gripper-only.disable",
                )
                assert disabled["lifecycle"] == "prepared", disabled
                after = client.diagnostics()["status"]
                target = position_target(after)
                operations_before_refusal = after["control_state"]["manual_operations"]
                refused = client.submit(
                    OperationIntentRequest.model_validate(
                        _direct_control_gripper_operation(
                            after, label="gripper-only.disabled-command",
                            position=preset_position(target, "closed_state_ref"),
                        )
                    ), trusted_principal_id=None,
                )
                assert refused["ok"] is False, refused
                assert refused["error"]["reason"] == (
                    "component_not_enabled"
                ), refused
                assert client.diagnostics()["status"]["control_state"][
                    "manual_operations"
                ] == operations_before_refusal
                lifecycle(
                    "enable", "gripper-only.enable-again",
                )
                enabled = client.diagnostics()["status"]
                target = position_target(enabled)
                retried_goal = opposite_position(enabled, target)
                retried = client.submit(
                    OperationIntentRequest.model_validate(
                        _direct_control_gripper_operation(
                            enabled, label="gripper-only.command-after-enable",
                            position=retried_goal,
                        )
                    ), trusted_principal_id=None,
                )
                assert retried["ok"] is True, retried
                completed_and_retired(retried["accepted"]["operation_id"])
                observed_reached(enabled, retried_goal)
        except BaseException:
            keep_failure_evidence(owner_root)
            raise


def test_mock_data_exchange_records_each_settlement_and_raises_the_declared_alarm(
    tmp_path: Path,
) -> None:
    from manyforge_behavior.catalog import NodeCatalog
    from manyforge_composer.backend.authoring_forest import empty_authoring
    from manyforge_composer.backend.scenario_artifacts import (
        build_scenario_document,
        save_scenario_artifact,
    )
    from manyforge_headless_api.process_tests.test_managed_execution_path import (
        _run_component_action,
    )

    scenario_id = "data_exchange_process"
    scenario = tmp_path / f"{scenario_id}.scenario"
    authoring = empty_authoring(NodeCatalog(NODE_CATALOG))
    parameters = {
        "target": "inspection", "operation": "inspect", "inputs": {},
        "outputs": {"accepted": "inspection.accepted"},
    }
    authoring.update({
        "blackboard": {
            "namespaces": [{"namespace_id": "inspection", "owner": "program"}],
            "keys": [{"key": "inspection.accepted", "type": "bool",
                      "access": "read_write", "persistence": "run"}],
        },
        "forest": [{
            "node_id": "sequence", "instance_id": "inspection.sequence", "parameters": {},
            "children": [
                {"node_id": "data.exchange", "instance_id": node, "parameters": parameters,
                 "children": []}
                for node in ("inspection.first", "inspection.second")
            ],
        }],
    })
    description = {
        "interface": "manyforge.data_exchange.v1",
        "device": {"vendor": "ManyForge", "model": "Process inspection", "adapter_version": "1.0.0"},
        "operations": [{
            "name": "inspect", "stop": "atomic",
            "inputs": [{"key": "optional_input", "type": "bool", "presence": "omittable"}],
            "outputs": [{"key": "accepted", "type": "bool"}, {"key": "serial", "type": "int64"}],
            "errors": [{
                "code": "inspection_reply_lost", "reasons": ["no_reply"],
                "outcome": "effect_unknown", "alarm": "medium",
                "details": [{"key": "trigger", "type": "int64"}],
            }],
        }],
    }
    save_scenario_artifact(
        build_scenario_document(
            scenario_id=scenario_id, name=scenario_id, description="",
            program_draft=authoring,
            deployment_draft={
                "api_version": "manyforge.deployment_intent.v4",
                "collision_rules": [{"rule_id": "everything", "clearance_m": 0.001}],
                "components": [{
                    "component_id": "inspection", "component_profile_id": "data_exchange_v0",
                    "target_settings": {}, "lane": "mock",
                    "configuration": {
                        "runtime_kind": "data_exchange",
                        "runtime_configuration": {"description": description},
                    },
                    "lanes": {"mock": {"mock_results": {"inspect": [
                        {"outcome": "completed", "outputs": {
                            "accepted": True, "serial": "9223372036854775807",
                        }},
                        {"outcome": "effect_unknown", "error": {
                            "code": "inspection_reply_lost", "reason": "no_reply",
                            "details": {"trigger": 2},
                        }},
                    ]}}},
                }],
                "attachments": [], "policies": {},
            },
            manyforge_version="0.5.0", last_known_status="ready",
        ),
        str(scenario), allowed_roots=[str(tmp_path)], overwrite=False,
    )

    with _program_surface_stack(composer_fs_roots=(tmp_path,)) as stack:
        stack.wait_authoring_admission(expected_allowed=True)
        stack.start_composer()
        stack.wait_composer()
        with (
            HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer,
            HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless,
        ):
            loaded = _apply_command(
                composer, "/api/scenario/load", {"path": str(scenario)}, timeout_seconds=30.0,
            )
            assert loaded["end"]["outcome"] == "succeeded", loaded
            _run_component_action(stack.execution_run_root, "inspection", "prepare")
            _run_component_action(stack.execution_run_root, "inspection", "enable")
            applied = composer.program_applied()
            draft = composer.request("GET", "/api/program/draft")["program"]
            reply = headless.program_run_start({
                "request_key": _request_key(), "source_label": "data_exchange_process_test",
                "scenario_id": scenario_id,
                "source_document_digest": applied["source_document_digest"],
                "expected_applied_record_digest": applied["source"]["record_digest"],
                "draft_program_revision": draft["program_revision"],
            })
            started = _started_run(*_runner_command_end(headless, reply, timeout_seconds=10.0))
            run_id = started["capture"]["program_run_id"]

            deadline = time.monotonic() + 10.0
            while True:
                terminal = headless.program_run(run_id, application_start_id=stack.application_start_id)
                page = headless.history(params=(
                    ("application_start_id", stack.application_start_id),
                    ("program_run_id", str(run_id)),
                    ("event_types", "data_exchange_finished"),
                ))
                alarms = [
                    alarm for alarm in headless.alarms()["alarms"]
                    if alarm["definition_id"] == "manyforge.runtime.data_exchange_medium"
                ]
                if terminal["state"] in {"succeeded", "failed", "stopped"} and len(page["events"]) >= 2 and alarms:
                    break
                assert time.monotonic() < deadline, (terminal, page, alarms)
                time.sleep(0.05)

            assert terminal["state"] == "failed", terminal
            assert len(page["events"]) == 2, page
            details = [
                headless.history_detail(row["sequence"])["event"]["payload"]
                for row in page["events"]
            ]
            success_record, failure_record = sorted(details, key=lambda row: row["native_sequence"])
            success = success_record["journal_payload"]
            failure = failure_record["journal_payload"]
            assert success["component_id"] == failure["component_id"] == "inspection"
            assert success["operation"] == failure["operation"] == "inspect"
            assert success["program_run_id"] == failure["program_run_id"] == run_id
            assert success["node_instance_id"] == "inspection.first"
            assert failure["node_instance_id"] == "inspection.second"
            assert success["outcome"] == "completed" and success["error"] is None
            assert {row["name"]: row["value"] for row in success["outputs"]} == {
                "accepted": True, "serial": "9223372036854775807",
            }
            assert failure["outcome"] == "effect_unknown" and failure["outputs"] == []
            assert failure["error"]["details"]["adapter_code"] == "inspection_reply_lost"
            assert failure["error_details"] == [{"name": "trigger", "value": 2}]
            (alarm,) = alarms
            assert alarm["subject"]["subject_kind"] == "data_exchange_occurrence"
            assert alarm["subject"]["subject_id"].startswith("inspection/")
            assert alarm["priority"] == "medium"
            assert alarm["lifecycle_state"] == "returned_unacknowledged"
            assert alarm["details"]["error_reference"] == failure_record["error_reference"]


def test_lane_free_cell_runs_a_program_with_data_exchange_a_wait_and_a_stop(
    tmp_path: Path,
) -> None:
    """OD-625: a cell of lane-free components alone (here one Mock data
    exchange device, no control domain) Loads and runs a Program end to end:
    a data exchange read, a check of its value, a wait, a data exchange write
    of the read value and a check of its reply. An operator Stop during the
    wait holds the run, and Resume finishes it. A second Scenario with the
    same Deployment and another Program then Loads, keeping the component
    enabled (a Program-only Apply refreshes the retained view), and runs
    too."""

    from manyforge_behavior.catalog import NodeCatalog
    from manyforge_composer.backend.authoring_forest import empty_authoring
    from manyforge_composer.backend.scenario_artifacts import (
        build_scenario_document,
        save_scenario_artifact,
    )
    from manyforge_headless_api.process_tests import example_runs as runs
    from manyforge_headless_api.process_tests.test_managed_execution_path import (
        _component_states,
        _run_component_action,
    )

    description = {
        "interface": "manyforge.data_exchange.v1",
        "device": {"vendor": "ManyForge", "model": "Process batch station", "adapter_version": "1.0.0"},
        "operations": [
            {"name": "read_batch", "stop": "atomic", "inputs": [], "errors": [],
             "outputs": [{"key": "batch", "type": "string", "max_length": 16}]},
            {"name": "write_batch", "stop": "atomic", "errors": [],
             "inputs": [{"key": "batch", "type": "string", "max_length": 16}],
             "outputs": [{"key": "accepted", "type": "bool"}]},
        ],
    }
    deployment = {
        "api_version": "manyforge.deployment_intent.v4",
        "collision_rules": [{"rule_id": "everything", "clearance_m": 0.001}],
        "components": [{
            "component_id": "station", "component_profile_id": "data_exchange_v0",
            "target_settings": {}, "lane": "mock",
            "configuration": {
                "runtime_kind": "data_exchange",
                "runtime_configuration": {"description": description},
            },
            "lanes": {"mock": {"mock_results": {
                "read_batch": [{"outcome": "completed", "outputs": {"batch": "B-41"}}] * 2,
                "write_batch": [{"outcome": "completed", "outputs": {"accepted": True}}],
            }}},
        }],
        "attachments": [], "policies": {},
    }

    def read(instance_id: str) -> dict:
        return {"node_id": "data.exchange", "instance_id": instance_id, "children": [],
                "parameters": {"target": "station", "operation": "read_batch", "inputs": {},
                               "outputs": {"batch": "cell.batch"}}}

    def check(instance_id: str, key: str, value: object) -> dict:
        return {"node_id": "logic.check_value", "instance_id": instance_id, "children": [],
                "parameters": {"key": key, "value": value}}

    def save(scenario_id: str, children: list[dict]) -> Path:
        authoring = empty_authoring(NodeCatalog(NODE_CATALOG))
        authoring.update({
            "blackboard": {
                "namespaces": [{"namespace_id": "cell", "owner": "program"}],
                # Canonical-sorted by key, as a Program requires.
                "keys": [
                    {"key": "cell.accepted", "type": "bool", "access": "read_write", "persistence": "run"},
                    {"key": "cell.batch", "type": "string", "access": "read_write", "persistence": "run"},
                ],
            },
            "forest": [{"node_id": "sequence", "instance_id": "cell.sequence",
                        "parameters": {}, "children": children}],
        })
        path = tmp_path / f"{scenario_id}.scenario"
        save_scenario_artifact(
            build_scenario_document(
                scenario_id=scenario_id, name=scenario_id, description="",
                program_draft=authoring, deployment_draft=deployment,
                manyforge_version="0.5.0", last_known_status="ready",
            ),
            str(path), allowed_roots=[str(tmp_path)], overwrite=False,
        )
        return path

    # The Stop is sent once the wait runs; the wait outlasts the Stop's round
    # trip on a loaded machine (OD-240). Held time does not count.
    first = save("lane_free_process", [
        read("cell.read"),
        check("cell.check_batch", "cell.batch", "B-41"),
        {"node_id": "timer", "instance_id": "cell.wait", "children": [],
         "parameters": {"duration_s": 30.0}},
        {"node_id": "data.exchange", "instance_id": "cell.write", "children": [],
         "parameters": {"target": "station", "operation": "write_batch", "inputs": {},
                        "outputs": {"accepted": "cell.accepted"}},
         "value_sources": {"inputs.batch": {"kind": "blackboard_key", "reference": "cell.batch"}}},
        check("cell.check_accepted", "cell.accepted", True),
    ])
    second = save("lane_free_process_reloaded", [
        read("cell.read_again"),
        check("cell.check_batch_again", "cell.batch", "B-41"),
    ])

    with _program_surface_stack(composer_fs_roots=(tmp_path,)) as stack:
        stack.wait_authoring_admission(expected_allowed=True)
        stack.start_composer()
        stack.wait_composer()
        with (
            HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer,
            HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless,
        ):
            def load(path: Path, *, kept: bool) -> dict:
                loaded = _apply_command(
                    composer, "/api/scenario/load", {"path": str(path)}, timeout_seconds=30.0,
                )
                assert loaded["end"]["outcome"] == "succeeded", loaded
                graph = headless.manager_graph()["cell_graph"]
                assert graph["control_domains"] == [] and graph["control_bindings"] == [], graph
                assert [row["controllable_component_id"]
                        for row in graph["controllable_components"]] == ["station"], graph
                (state,) = [row for row in _component_states(stack.execution_run_root)
                            if row["component_id"] == "station"]
                if kept:
                    # Kept by the host with its adapter and state: no
                    # prepare or enable. A replaced component is a finding.
                    assert state["lifecycle"] == "enabled", state
                else:
                    _run_component_action(stack.execution_run_root, "station", "prepare")
                    _run_component_action(stack.execution_run_root, "station", "enable")
                return composer.program_applied()

            def start(scenario_id: str, applied: dict) -> int:
                stack.wait_authoring_admission(expected_allowed=True)
                draft = composer.request("GET", "/api/program/draft")["program"]
                reply = headless.program_run_start({
                    "request_key": _request_key(), "source_label": "lane_free_process_test",
                    "scenario_id": scenario_id,
                    "source_document_digest": applied["source_document_digest"],
                    "expected_applied_record_digest": applied["source"]["record_digest"],
                    "draft_program_revision": draft["program_revision"],
                })
                started = _started_run(*_runner_command_end(headless, reply, timeout_seconds=10.0))
                return started["capture"]["program_run_id"]

            def exchanges(run_id: int) -> list[dict]:
                page = headless.history(params=(
                    ("application_start_id", stack.application_start_id),
                    ("program_run_id", str(run_id)),
                    ("event_types", "data_exchange_finished"),
                ))
                return sorted(
                    (headless.history_detail(row["sequence"])["event"]["payload"]["journal_payload"]
                     for row in page["events"]),
                    key=lambda row: row["node_instance_id"],
                )

            def ended(run_id: int) -> dict:
                # Bounds a true end (OD-240): the 30 s wait plus margin.
                deadline = time.monotonic() + 120.0
                while True:
                    terminal = headless.program_run(run_id, application_start_id=stack.application_start_id)
                    if terminal["state"] in {"succeeded", "failed", "stopped"}:
                        return terminal
                    assert time.monotonic() < deadline, terminal
                    time.sleep(0.05)

            applied = load(first, kept=False)
            run_id = start("lane_free_process", applied)
            # The run is in its wait (live run state, not History).
            deadline = time.monotonic() + 30.0
            while True:
                run = headless.program_run(run_id, application_start_id=stack.application_start_id)
                if "cell.wait" in run["node_running_since_utc_ns"]:
                    break
                assert run["state"] not in {"succeeded", "failed", "stopped"}, run
                assert time.monotonic() < deadline, run
                time.sleep(0.05)
            stopped = composer.program_run_motion_stop(run_id, {
                "request_key": _request_key(),
                "application_start_id": stack.application_start_id,
                "source_label": "lane_free_process_test",
                "program_run_id": run_id,
                "group_ids": ["all"],
                "reason": "lane-free Stop during the wait",
            })
            _runner_command_succeeded(composer, stopped)
            assert runs.wait_held_or_ended(composer, run_id) == "held"
            # Held, the run does not write.
            assert [row["node_instance_id"] for row in exchanges(run_id)] == ["cell.read"]
            runs.resume_all(composer, run_id)
            terminal = ended(run_id)
            assert terminal["state"] == "succeeded", terminal
            read_record, write_record = exchanges(run_id)
            assert read_record["node_instance_id"] == "cell.read", read_record
            assert write_record["node_instance_id"] == "cell.write", write_record
            for record in (read_record, write_record):
                assert record["component_id"] == "station" and record["program_run_id"] == run_id
                assert record["outcome"] == "completed" and record["error"] is None, record
            assert {row["name"]: row["value"] for row in read_record["outputs"]} == {"batch": "B-41"}
            assert {row["name"]: row["value"] for row in write_record["outputs"]} == {"accepted": True}

            # Another Program on the same Deployment: the cell keeps its
            # component and runs it.
            applied = load(second, kept=True)
            run_id = start("lane_free_process_reloaded", applied)
            terminal = ended(run_id)
            assert terminal["state"] == "succeeded", terminal
            assert [row["node_instance_id"] for row in exchanges(run_id)] == ["cell.read_again"]


_PERCEPTION_SKIP = pytest.mark.skipif(
    not (_REPOSITORY_ROOT / "components" / "perception").is_dir(),
    reason="the perception component belongs to the bin-picking stack",
)

_PERCEPTION_CUBE = (
    "v 0 0 0\nv 0.02 0 0\nv 0.02 0.02 0\nv 0 0.02 0\n"
    "v 0 0 0.02\nv 0.02 0 0.02\nv 0.02 0.02 0.02\nv 0 0.02 0.02\n"
    "f 1 3 2\nf 1 4 3\nf 5 6 7\nf 5 7 8\nf 1 2 6\nf 1 6 5\n"
    "f 2 3 7\nf 2 7 6\nf 3 4 8\nf 3 8 7\nf 4 1 5\nf 4 5 8\n"
)


def _stage_perception_scenario(
    tmp_path: Path, scenario_id: str, *, with_arm: bool,
    camera_binding: str | None = "bin_camera", camera_in_cell: bool = True,
    camera_lane: str = "mock",
) -> Path:
    """A perception Scenario below ``tmp_path``. The shipped Mock Lite 6
    bin-picking Deployment (its rows reach the example models as
    ``../../manyforge_example_models``) is the base: the Scenario lives in
    ``tmp_path/examples`` beside a copy of the model sources, so every model
    path resolves inside the allowed root. The perception row is replaced
    (nested workpiece model, the cube staged in the Scenario's own meshes
    folder) and keeps the shipped camera binding. Without an arm the cell is
    the Mock root camera and the perception component only."""

    from manyforge_behavior.catalog import NodeCatalog
    from manyforge_composer.backend.authoring_forest import empty_authoring
    from manyforge_composer.backend.scenario_artifacts import (
        build_scenario_document,
        save_scenario_artifact,
    )

    models = tmp_path / "manyforge_example_models"
    if not models.exists():
        shutil.copytree(_REPOSITORY_ROOT / "manyforge_example_models", models)
    shipped = json.loads(
        (_REPOSITORY_ROOT / "examples" / "mock_lite6_bin_pick_parts.scenario"
         / "deployment.yaml").read_text())
    camera = next(row for row in shipped["components"] if row["component_id"] == "bin_camera")
    if camera_lane != "mock":
        # A camera of another lane; the Isaac lane names its image topics.
        camera = {**camera, "lane": camera_lane, "configuration": {
            "runtime_kind": "ros2_control",
            "runtime_configuration": {"camera": {"topics": {
                "color_camera_info": "/rgb/camera_info", "color_image": "/rgb/image",
                "depth_camera_info": "/rgb/camera_info", "depth_image": "/depth"}}},
        }}

    def part(x: float) -> dict:
        return {"class_name": "bracket",
                "pose_in_cell": {"orientation_xyzw": [0.0, 0.0, 0.0, 1.0],
                                 "position_m": [x, 0.0, 0.0075]}}

    symmetry = {"continuous_axes": [], "discrete_rotations_xyzw": [[0.0, 0.0, 0.0, 1.0]]}
    runtime = {
        "failed_mark_match_tolerance_m": 0.01, "max_instances": 16,
        "mock": {"bin_contents": [part(0.25), part(0.30), part(0.35)]},
        "order_policy": "highest_first",
        "workpiece_model": {
            "model_id": "bracket", "model_revision": "1.0.0", "class_names": ["bracket"],
            "meshes": [{"mesh_id": "bracket", "class_names": ["bracket"],
                        "mesh_resource_uri": "meshes/bracket.obj", "symmetry": symmetry}],
        },
    }
    if camera_binding is not None:
        runtime["camera"] = {"component_id": camera_binding}
    perception = {
        "component_id": "bin_perception", "component_profile_id": "manyforge.perception",
        "lane": "mock", "target_settings": {},
        "configuration": {"runtime_kind": "perception", "runtime_configuration": runtime},
    }
    if with_arm:
        rows = [perception if row["component_id"] == "bin_perception"
                else camera if row["component_id"] == "bin_camera" else row
                for row in shipped["components"]]
        deployment = {**shipped, "components": rows}
    else:
        deployment = {
            "api_version": "manyforge.deployment_intent.v4",
            "collision_rules": [{"rule_id": "everything", "clearance_m": 0.001}],
            "components": [*([camera] if camera_in_cell else []), perception],
            "attachments": [], "policies": {},
        }

    target = {"component_id": "bin_perception", "command_target_id": "perception"}
    authoring = empty_authoring(NodeCatalog(NODE_CATALOG))
    authoring.update({
        "blackboard": {
            "namespaces": [{"namespace_id": "bin_pick", "owner": "program"}],
            "keys": [
                {"key": "bin_pick.observation", "type": "string", "access": "read_write",
                 "persistence": "run"},
                {"key": "bin_pick.part", "type": "scene_resource", "access": "read_write",
                 "persistence": "run"},
                {"key": "bin_pick.part_pose", "type": "stored_pose", "access": "read_write",
                 "persistence": "run"},
            ],
        },
        "forest": [{"node_id": "sequence", "instance_id": "cell.sequence", "parameters": {}, "children": [
            {"node_id": "perception.observe_parts", "instance_id": "cell.observe", "children": [],
             "parameters": {"target": target, "outcome_key": "bin_pick.observation"}},
            {"node_id": "logic.check_value", "instance_id": "cell.check_observed", "children": [],
             "parameters": {"key": "bin_pick.observation", "value": "observed"}},
            {"node_id": "perception.select_next_part", "instance_id": "cell.select", "children": [],
             "parameters": {"target": target, "part_key": "bin_pick.part",
                            "part_pose_key": "bin_pick.part_pose"}},
        ]}],
    })
    path = tmp_path / "examples" / f"{scenario_id}.scenario"
    path.parent.mkdir(exist_ok=True)
    save_scenario_artifact(
        build_scenario_document(
            scenario_id=scenario_id, name=scenario_id, description="",
            program_draft=authoring, deployment_draft=deployment,
            manyforge_version="0.5.0", last_known_status="ready",
        ),
        str(path), allowed_roots=[str(tmp_path)], overwrite=False,
    )
    (path / "meshes").mkdir(exist_ok=True)
    (path / "meshes" / "bracket.obj").write_text(_PERCEPTION_CUBE)
    return path


@_PERCEPTION_SKIP
@pytest.mark.parametrize("with_arm", [False, True], ids=["robot-less", "with-arm"])
def test_perception_runs_in_a_cell_with_and_without_a_robot_controller(
    tmp_path: Path, with_arm: bool
) -> None:
    """OD-625 follow-up: a perception component needs no robot controller,
    only its camera. The Mock perception component (nested workpiece model,
    three bin parts) bound to the Mock root camera `bin_camera`, alone in a
    cell with no control domain and beside a Mock Lite 6, Loads and runs
    Observe parts and Select next part to the end: the run start does not look
    for a controller profile of the perception component. The camera needs a
    valid cell-to-optical transform even without a robot."""

    from manyforge_headless_api.process_tests.test_managed_execution_path import (
        _component_states,
        _prepare_and_enable_all,
    )

    scenario_id = "perception_with_arm" if with_arm else "perception_robot_less"
    path = _stage_perception_scenario(tmp_path, scenario_id, with_arm=with_arm)
    expected_components = (
        {"bin_camera", "bin_perception", "lite6", "lite6_robot", "lite_gripper"}
        if with_arm else {"bin_camera", "bin_perception"})

    with _program_surface_stack(composer_fs_roots=(tmp_path,)) as stack:
        stack.wait_authoring_admission(expected_allowed=True)
        stack.start_composer()
        stack.wait_composer()
        with (
            HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer,
            HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless,
        ):
            loaded = _apply_command(
                composer, "/api/scenario/load", {"path": str(path)}, timeout_seconds=30.0,
            )
            assert loaded["end"]["outcome"] == "succeeded", loaded
            graph = headless.manager_graph()["cell_graph"]
            assert {row["controllable_component_id"]
                    for row in graph["controllable_components"]} == expected_components, graph
            assert bool(graph["control_domains"]) is with_arm, graph
            # Perception has no controller profile, with or without an arm.
            profiled = {
                profile["controllable_component_id"]
                for unit in graph["runtime_units"]
                for profile in (unit.get("configuration") or {}).get("controller_profiles", [])
            }
            assert "bin_perception" not in profiled and bool(profiled) is with_arm, profiled
            _prepare_and_enable_all(stack.execution_run_root)
            states = {row["component_id"]: row["lifecycle"]
                      for row in _component_states(stack.execution_run_root)}
            assert states["bin_perception"] == "enabled", states
            applied = composer.program_applied()
            stack.wait_authoring_admission(expected_allowed=True)
            draft = composer.request("GET", "/api/program/draft")["program"]
            reply = headless.program_run_start({
                "request_key": _request_key(), "source_label": "perception_lane_free_test",
                "scenario_id": scenario_id,
                "source_document_digest": applied["source_document_digest"],
                "expected_applied_record_digest": applied["source"]["record_digest"],
                "draft_program_revision": draft["program_revision"],
            })
            started = _started_run(*_runner_command_end(headless, reply, timeout_seconds=10.0))
            run_id = started["capture"]["program_run_id"]
            deadline = time.monotonic() + 60.0
            while True:
                terminal = headless.program_run(run_id, application_start_id=stack.application_start_id)
                if terminal["state"] in {"succeeded", "failed", "stopped"}:
                    break
                assert time.monotonic() < deadline, terminal
                time.sleep(0.05)
            assert terminal["state"] == "succeeded", terminal


@_PERCEPTION_SKIP
@pytest.mark.parametrize("fault", ["missing-camera", "camera-on-wrong-lane"])
def test_perception_without_a_camera_on_its_lane_is_refused_at_load(
    tmp_path: Path, fault: str
) -> None:
    """The perception component's camera is a camera component of the same
    lane (OD-477 N3). A binding to a camera that is not in the cell, or to a
    camera of another lane, is refused by Apply validation as
    `perception_configuration_invalid`; the Load ends without activating."""

    scenario_id = "perception_" + fault.replace("-", "_")
    path = _stage_perception_scenario(
        tmp_path, scenario_id, with_arm=False,
        camera_in_cell=fault != "missing-camera",
        camera_lane="isaac" if fault == "camera-on-wrong-lane" else "mock",
    )
    with _program_surface_stack(composer_fs_roots=(tmp_path,)) as stack:
        stack.wait_authoring_admission(expected_allowed=True)
        stack.start_composer()
        stack.wait_composer()
        with HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer:
            refused = _apply_command(
                composer, "/api/scenario/load", {"path": str(path)}, timeout_seconds=30.0,
            )
            assert refused["end"]["outcome"] in {"refused", "failed"}, refused
            assert "perception_configuration_invalid" in json.dumps(refused["end"]), refused


def test_logical_zero_component_scenario_applies_and_runs_without_robot_launch(
    tmp_path: Path,
) -> None:
    from manyforge_behavior.catalog import NodeCatalog
    from manyforge_composer.backend.authoring_forest import empty_authoring
    from manyforge_composer.backend.scenario_artifacts import (
        build_scenario_document,
        save_scenario_artifact,
    )

    # Use the normal Scenario writer and activation preparer. The latter owns
    # retention of the real empty model map; this test supplies no sealed DTO.
    authoring = empty_authoring(NodeCatalog(NODE_CATALOG))
    authoring.update({
        "forest": [{"node_id": "timer", "instance_id": "logical.wait",
                    "parameters": {"duration_s": 0.05}, "children": []}],
    })
    scenario_id = "logical_process_scenario"
    scenario = tmp_path / f"{scenario_id}.scenario"
    save_scenario_artifact(
        build_scenario_document(
            scenario_id=scenario_id, name=scenario_id, description="",
            program_draft=authoring,
            deployment_draft={
                "api_version": "manyforge.deployment_intent.v4",
                "collision_rules": [{"rule_id": "everything", "clearance_m": 0.001}],
                "attachments": [], "components": [], "policies": {},
            },
            manyforge_version="0.1.0", last_known_status="ready",
        ),
        str(scenario), allowed_roots=[str(tmp_path)], overwrite=False,
    )
    # POSIX socket paths are bounded: pytest's tmp_path is too long for the
    # stack's sockets, so the stack root is short.
    short_root = TemporaryDirectory(prefix="mf-logical-")
    stack_root = Path(short_root.name) / "stack"
    stack_root.mkdir()
    metadata = json.loads(_required_path("MANYFORGE_MANAGER_APPLY_METADATA").read_text("utf-8"))
    stack = ProcessStack(
        stack_root, package_root=_required_path("MANYFORGE_MANAGER_APPLY_PACKAGE_ROOT"),
        cell_id=metadata["cell_id"], enable_program_runner=True,
        composer_fs_roots=(tmp_path,), freshness_milliseconds=120_000,
    )
    try:
        stack.prepare_native_manager_fixture()
        stack.start_manager()
        stack.start_program_runner()
        stack.start_api()
        stack.wait_program_runner()
        stack.wait_authoring_admission(expected_allowed=True)
        stack.start_composer()
        stack.wait_composer()
        with (
            HeadlessHttpClient(stack.composer_url, timeout_seconds=30.0) as composer,
            HeadlessHttpClient(stack.base_url, timeout_seconds=10.0) as headless,
        ):
            # Load answers at acceptance; its row is followed to its end.
            loaded = _apply_command(
                composer, "/api/scenario/load", {"path": str(scenario)}, timeout_seconds=30.0
            )
            assert loaded["end"]["outcome"] == "succeeded", loaded
            # The Load's component rows are no longer replied: the cell lists none.
            assert headless.components() == [], loaded
            applied = composer.program_applied()
            assert applied["scenario_id"] == scenario_id, applied
            active = headless.manager_status()["status"]["active"]
            assert applied["retained_bundle_id"] == active["retained_bundle_id"], (applied, active)
            selected = headless.program_applied_status()
            assert selected["executable"] is True and selected["non_executable"] is None, selected
            assert selected["program_revision"] == applied["program_revision"], selected
            assert selected["program_binding_id"] == applied["program_binding_id"], selected
            assert selected["program"] is None, selected
            assert applied["program"]["api_version"] == "manyforge.program.v5", applied
            assert "component_roles" not in applied["program"], applied
            assert "target_roles" not in applied["program"], applied
            graph = headless.manager_graph()["cell_graph"]
            for field in ("controllable_components", "control_domains", "control_bindings", "model_instances"):
                assert graph[field] == [], graph
            binding = applied["program_binding"]
            assert binding["program_binding_id"] == applied["program_binding_id"], binding
            assert binding["program_revision"] == applied["program_revision"], binding
            assert binding["api_version"] == "manyforge.program_binding.v4", binding
            assert binding["component_bindings"] == [], binding
            assert binding["target_bindings"] == [], binding
            stack.wait_authoring_admission(expected_allowed=True)
            draft = composer.request("GET", "/api/program/draft")["program"]
            reply = headless.program_run_start({
                "request_key": _request_key(), "source_label": "logical_process_test",
                "scenario_id": scenario_id,
                "source_document_digest": applied["source_document_digest"],
                "expected_applied_record_digest": applied["source"]["record_digest"],
                "draft_program_revision": draft["program_revision"],
            })
            started = _started_run(*_runner_command_end(headless, reply, timeout_seconds=10.0))
            capture = started["capture"]
            assert capture["program_revision"] == applied["program_revision"], started
            assert capture["program_binding_id"] == applied["program_binding_id"], started
            deadline = time.monotonic() + 10.0
            while True:
                terminal = headless.program_run(
                    capture["program_run_id"],
                    application_start_id=stack.application_start_id,
                )
                if terminal["state"] in {"succeeded", "failed", "stopped"}:
                    assert terminal["state"] == "succeeded", terminal
                    break
                assert time.monotonic() < deadline, terminal
                time.sleep(0.01)
            assert terminal["capture"] == capture, terminal
            assert not list(stack.root.rglob("controller-launch-artifacts")), stack.root
            assert not list(stack.root.rglob("controller_launch_artifacts.json")), stack.root
    except BaseException:
        stack.log.flush()
        keep_failure_evidence(stack_root)
        raise
    finally:
        stack.close()
        short_root.cleanup()
