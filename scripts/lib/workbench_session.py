"""Cold sessions for the development workbench; never starts old journal owners.

Selection is called only after compose proves the old container stopped and no
live container has an overlapping bind. The caller holds the installation root
flock across selection and docker run. The child takes that same lock for life.
The selection itself is shared with the operator launcher
(``manyforge_operator.run_session``, loaded by ``export_retention``); this
module adds the Docker process-set boundary and the dev state root's own
entries.
"""
from __future__ import annotations

import fcntl
import json
import os
from pathlib import Path
import re
import sys
import time
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from scripts.lib.export_retention import run_session

_check_root_identity = run_session._check_root_identity
_marker = run_session._marker
_read = run_session._read
_safe_path = run_session._safe_path
_write = run_session._write
claim_selected = run_session.claim_selected
record_stopped = run_session.record_stopped

# The dev state root's own kept entries besides the session entries.
STABLE_ENTRIES = frozenset({
    "evidence",
    # The simulated PLC's own per-device settings, kept across sessions.
    "sim_plc",
    # The History directory, and the earlier History file kept beside it.
    "history",
    *("history.sqlite3" + suffix for suffix in ("", "-wal", "-shm", "-journal", ".headless-owner.lock")),
})


class SessionMarkerOutdated(ValueError):
    """The previous session's marker has an older format and its session may
    still be running: it is preserved and the operator is told what to do."""

    code = "development_workbench_session_marker_outdated"


def _older_marker(root: Path) -> dict | None:
    """``current/session.json`` of another marker format, or None."""
    try:
        older = _read(root / "current/session.json")
    except (OSError, ValueError):
        return None
    found = older.get("schema_version")
    if (not isinstance(found, str) or found == run_session.MARKER_SCHEMA
            or run_session.OLDER_MARKER_SCHEMA.fullmatch(found) is None):
        return None
    return older


def parse_locked_identity(value: str) -> tuple[int, int]:
    """Parse host-held ``dev:ino`` identity from ``stat -L -c '%d:%i'``."""
    match = re.fullmatch(r"([0-9]+):([0-9]+)", value.strip())
    if match is None:
        raise ValueError(f"invalid locked root identity: {value!r}")
    return int(match[1]), int(match[2])


def _older_session_stopped(root: Path, older: dict, *, docker_state: dict) -> None:
    """Prove a session of an older marker format stopped, from its own facts.

    The caller holds the root's lifetime lock (a direct owner holds it while
    it lives) and has proved that no live container binds the root. A
    container the marker names must also be stopped or removed, and no live
    container may carry the session's label.
    """
    found = older["schema_version"]

    def refuse(reason: str) -> SessionMarkerOutdated:
        return SessionMarkerOutdated(
            f"previous session marker {root / 'current/session.json'} is {found} (an older "
            f"build) and {reason}: stop it with the build that started it, then start again; "
            "preserved")

    boundary = older.get("process_boundary")
    session_id = older.get("session_id")
    if (isinstance(boundary, dict) and boundary.get("kind") == "docker"
            and isinstance(session_id, str) and boundary.get("container_id")):
        try:
            _docker_boundary_stopped(root, {"session_id": session_id, "process_boundary": boundary},
                                     docker_state=docker_state)
        except ValueError as error:
            raise refuse(f"its session may still be running ({error})") from error
    if isinstance(session_id, str) and re.fullmatch(r"[0-9a-f]{32}", session_id):
        by_session = docker_state.get("older_session_ids")
        if not isinstance(by_session, dict) or session_id not in by_session:
            raise refuse("Docker could not list its containers")
        live_ids = by_session[session_id]
        if live_ids is None:
            raise refuse("Docker could not list its containers")
        if live_ids:
            raise refuse("a container of its session is running: " + str(live_ids[0]))


def prepare_session(root: Path, session_id: str, *, lock_fd: int,
                    process_boundary: dict | None = None,
                    disk_limits: run_session.DiskLimits | None = None,
                    locked_identity: tuple[int, int] | None = None) -> dict:
    """Select fresh current for the dev state root. Requires Docker exclusion.

    First ManyForge's own obsolete files are pruned and the free-space floor
    is checked (run_session.DiskBelowFloor), before anything is written.
    ``disk_limits`` come from the site settings file (default: the defaults).
    """
    removed = run_session.RemovedFiles()
    run_session.prepare_disk(_safe_path(root), lock_fd, disk_limits or run_session.DiskLimits(),
                             removed=removed)
    return run_session.prepare_session(root, session_id, lock_fd=lock_fd, stable_entries=STABLE_ENTRIES,
                            process_boundary=process_boundary, locked_identity=locked_identity,
                            removed=removed)


def _docker_boundary_stopped(root: Path, marker: dict, *, docker_state: dict) -> None:
    """Docker authority over the recorded occurrence, never a bare PID/name."""
    boundary = marker.get("process_boundary")
    if (isinstance(boundary, dict) and boundary.get("kind") == "docker" and boundary.get("container_id") is None
            and (docker_state.get("session_containers") or {}).get(marker.get("session_id")) == []):
        # Docker lists no container, running or stopped, labelled with this session: its
        # start failed before the container existed, so no process of the session ran.
        return
    if not isinstance(boundary, dict) or boundary.get("kind") != "docker" or not boundary.get("container_id"):
        raise ValueError("old process-set termination is unproved; preserve this session and obtain its exact stopped-process evidence")
    identity = boundary["container_id"]
    inspected_map = docker_state.get("inspected") or {}
    if identity in inspected_map and inspected_map[identity] is not None:
        inspected_stdout = inspected_map[identity]
    else:
        all_ids = docker_state.get("all_container_ids")
        if isinstance(all_ids, list) and all(re.fullmatch(r"[0-9a-f]{64}", str(value)) for value in all_ids) and identity not in all_ids:
            evidence = root / "evidence"
            if not (evidence.is_dir() and any(
                    (run_session._session_metadata(folder / "docker-inspect.json") or {}).get("container_id") == identity
                    for folder in evidence.iterdir()
                    if not folder.name.endswith(".partial") and not folder.is_symlink())):
                print(f"WARNING ManyForge previous container {identity} was removed without console evidence", file=sys.stderr)
            return
        raise ValueError("Docker could not prove recorded previous container terminated: " + identity)
    if len(inspected_stdout.encode()) > 64 * 1024:
        raise ValueError("oversized previous-container inspection; preserved")
    row = json.loads(inspected_stdout)
    state = row.get("State", {})
    labels = row.get("Config", {}).get("Labels") or {}
    roots = [Path(mount["Source"]).resolve() for mount in row.get("Mounts", []) if mount.get("Type") == "bind" and mount.get("Destination") == "/tmp/manyforge-state"]
    if (row.get("Id") != identity or state.get("Status") not in {"exited", "dead", "created"}
            or state.get("Running") is not False or state.get("Paused", False) is not False
            or state.get("Restarting", False) is not False
            or labels.get("manyforge.workbench-session") != marker["session_id"]
            or roots != [root.resolve()]):
        raise ValueError("recorded previous container is live, changed or foreign; preserved: " + identity)


def prepare_docker_session(root: Path, session_id: str, *, lock_fd: int | None = None,
                           locked_identity: tuple[int, int] | None = None,
                           stopped_container_receipt: Path | None = None,
                           disk_limits: run_session.DiskLimits | None = None,
                           docker_state: dict) -> dict:
    root = _safe_path(root)
    opened_fd: int | None = None
    if lock_fd is None:
        if locked_identity is None:
            raise ValueError("session selection requires lock_fd or locked_identity")
        opened_fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        lock_fd = opened_fd
    try:
        _check_root_identity(root, lock_fd, expected_identity=locked_identity)
        if locked_identity is None:
            fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        older_archived = False
        marker = _marker(_safe_path(root / "current", root))
        if marker is not None:
            if marker.get("disposition") != "stopped" or marker.get("shutdown") != "clean":
                _docker_boundary_stopped(root, marker, docker_state=docker_state)
        elif (root / "current").exists() and not (root / ".session-selection.json").exists():
            if stopped_container_receipt is None:
                # After an upgrade the previous session's marker has an older
                # format: archive it when its own facts prove it stopped.
                older = _older_marker(root)
                if older is None:
                    raise ValueError("previous session has no exact stopped process-set proof; preserved")
                _older_session_stopped(root, older, docker_state=docker_state)
                older_archived = True
            else:
                receipt = _read(stopped_container_receipt)
                state = receipt.get("state", {})
                roots = [Path(mount["Source"]).resolve() for mount in receipt.get("mounts", []) if mount.get("Type") == "bind" and mount.get("Destination") == "/tmp/manyforge-state"]
                if (re.fullmatch(r"[0-9a-f]{64}", str(receipt.get("container_id", ""))) is None
                        or state.get("running") is not False or state.get("status") not in {"exited", "dead", "created"}
                        or roots != [root]):
                    raise ValueError("stopped-container receipt does not prove this root; preserved")
        selected = prepare_session(root, session_id, lock_fd=lock_fd, process_boundary={"kind": "docker", "container_id": None},
                                   disk_limits=disk_limits, locked_identity=locked_identity)
        if older_archived:
            # The line names the archive and the marker format the report records.
            report = selected["previous_session"]
            print(f"ManyForge archived the previous session (marker {report['archived_older_marker']}, "
                  f"an older build) to {root / report['archive_relative_path']}", file=sys.stderr)
        return selected
    finally:
        if opened_fd is not None:
            os.close(opened_fd)


def bind_container(root: Path, session_id: str, container_id: str, *,
                   lock_fd: int | None = None,
                   locked_identity: tuple[int, int] | None = None) -> None:
    root = _safe_path(root)
    opened_fd: int | None = None
    if lock_fd is None:
        if locked_identity is None:
            raise ValueError("binding a container requires lock_fd or locked_identity")
        opened_fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        lock_fd = opened_fd
    try:
        _check_root_identity(root, lock_fd, expected_identity=locked_identity)
        if locked_identity is None:
            fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        marker = _marker(root / "current")
        if (not re.fullmatch(r"[0-9a-f]{64}", container_id) or marker is None
                or marker["session_id"] != session_id or marker["launcher_claimed"]
                or marker["process_boundary"] != {"kind": "docker", "container_id": None}):
            raise ValueError("container occurrence cannot bind this selected session; preserved")
        marker["process_boundary"] = {"kind": "docker", "container_id": container_id}
        _write(root / "current/session.json", marker)
    finally:
        if opened_fd is not None:
            os.close(opened_fd)


class Session:
    """One lifetime root lock, never inherited by service children."""
    def __init__(self, root: Path, session_id: str):
        self.root = _safe_path(root)
        self.fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            # Host holds this through docker run and releases immediately after.
            while True:
                selected = _marker(_safe_path(self.root / "current", self.root))
                if not selected or selected.get("session_id") != session_id:
                    raise ValueError("selected workbench session changed before launch")
                if selected.get("launcher_claimed") is True:
                    raise ValueError("selected workbench session already has a launcher")
                try:
                    fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    break
                except BlockingIOError:
                    time.sleep(0.05)
            _check_root_identity(self.root, self.fd)
            self.marker = _marker(_safe_path(self.root / "current", self.root))
            if not self.marker or self.marker["session_id"] != session_id or self.marker["disposition"] != "started" or self.marker.get("launcher_claimed") is True:
                raise ValueError("selected workbench session is missing, changed or partial")
            if self.marker["process_boundary"] == {"kind": "docker", "container_id": None}:
                raise ValueError("selected Docker occurrence was not durably bound; preserved")
            self.marker = dict(self.marker, launcher_claimed=True)
            _write(self.root / "current/session.json", self.marker)
        except BaseException:
            os.close(self.fd)
            raise

    @classmethod
    def direct(cls, root: Path, disk_limits: run_session.DiskLimits | None = None) -> Session:
        """Direct startup shares the lock; never infer legacy PID termination."""
        root = _safe_path(root)
        descriptor = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
            _check_root_identity(root, descriptor)
            current = root / "current"
            if current.exists():
                marker = _marker(_safe_path(current, root))
                if not marker or marker.get("disposition") != "stopped" or marker.get("shutdown") != "clean":
                    raise ValueError("direct startup cannot prove the previous unclosed process set stopped; preserve its exact stopped-process evidence")
            marker = claim_selected(root, prepare_session(root, uuid.uuid4().hex, lock_fd=descriptor,
                                                          disk_limits=disk_limits))
            instance = cls.__new__(cls)
            instance.root, instance.fd, instance.marker = root, descriptor, marker
            return instance
        except BaseException:
            os.close(descriptor)
            raise

    def stopped(self, *, verified: bool, manager_returncode: int | None = None,
                failure: dict | None = None, removed: run_session.RemovedFiles | None = None) -> None:
        record_stopped(self.root, self.fd, self.marker, verified=verified,
                       manager_returncode=manager_returncode, failure=failure, removed=removed)

    def close(self) -> None:
        os.close(self.fd)
