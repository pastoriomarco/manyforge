"""Run selection shared by both launchers; never starts old journal owners.

Before any application process starts, the launcher moves the previous run's
``current/`` directory into ``previous-runs/<id>``, seals it, writes a
previous-run report and creates a fresh, empty ``current/`` (build spec
2026-11-12, 4.2). The development workbench and the operator launcher both
call :func:`prepare_session`; each passes the top-level entries its own root
may hold. The caller holds the root directory's flock for the whole start.
"""
from __future__ import annotations

from contextlib import closing
from dataclasses import dataclass, field
from datetime import datetime, timezone
import fcntl
import ipaddress
import json
import math
import os
from pathlib import Path
import re
import shutil
import sqlite3
import stat
import sys
import tempfile
import time
from typing import Callable, Mapping
import unicodedata
import uuid

from manyforge_headless_api.error_render import cut_to_ceiling, render_token

# v3: the marker carries the run's application end and the Manager's exit;
# the selection, which holds a marker, follows it.
MARKER_SCHEMA = "manyforge.workbench_session.v3"
SELECTION_SCHEMA = "manyforge.workbench_session_selection.v3"
# v2: the archive is previous-runs/<id>; unfinished operations are listed
# (contract 1.7 "Session report", 1.14; BS 4.4). v3: three journal families;
# the Scene is held in memory and leaves no journal. v4: v3, the run's
# application end and the older marker format of a session archived at an
# upgrade. v5: v4 without the `program_cycle` family (OD-498 (b): the Program
# engine keeps no journal; the Kernel journal records its effects). Headless
# still files a pending v4, v3 or v2 report as recorded.
REPORT_SCHEMA = "manyforge.workbench_previous_session.v5"
# Any other marker format: a session of an older build, found after an upgrade.
OLDER_MARKER_SCHEMA = re.compile(r"manyforge\.workbench_session\.v[0-9]{1,4}")
# Written once by the Manager at the end of its stop sequence:
# <manager-run-root>/application-end.json, below current/.
APPLICATION_END_SCHEMA = "manyforge.application_end.v2"
# The previous build's record (no ``history_delivery``), read after an upgrade.
_APPLICATION_END_V1_SCHEMA = "manyforge.application_end.v1"
_HISTORY_DELIVERY_CAUSES = frozenset({"peer_exit", "chain_break", "writer_loss", "forced",
                                      "host_final_export_failed"})
APPLICATION_END_RELATIVE_PATH = Path("manager-run/application-end.json")
_APPLICATION_ENDED_BY = frozenset(
    {"process_exit", "stop_signal", "shutdown_runtime", "manager_failure", "execution_host_stream_lost",
     "urgent_link_lost"}
)
JOURNAL_FAMILIES = ("manager", "kernel_operation")
MAXIMUM_REPORTED_OPERATIONS = 64
_TERMINAL_OPERATION_STATES = (
    "completed", "stopped", "failed", "interrupted", "intervention_required", "cancelled_pre_dispatch",
)
_ID = re.compile(r"[0-9a-f]{32}\Z")
_MAX_SCAN_ENTRIES = 100_000
# Exact atomic-write leftovers of this module at the root.
_ROOT_TEMPORARIES = frozenset({"..session-selection.json.next"})
# Entries every session root holds once a session was selected.
SESSION_ENTRIES = frozenset({
    "current", "previous-runs", "session-reports", ".session-selection.json",
})


def _safe_path(path: Path, root: Path | None = None) -> Path:
    # Resolve the selected root once; only descendants are forbidden symlinks.
    if root is None:
        return path.resolve()
    relative = path.relative_to(root)
    current = root
    for part in relative.parts:
        current = current / part
        if current.is_symlink():
            raise ValueError(f"symlink below session root: {current}")
    return path


def _check_root_identity(root: Path, root_fd: int | None = None, *,
                         expected_identity: tuple[int, int] | None = None) -> None:
    path_row = root.stat(follow_symlinks=False)
    actual = (path_row.st_dev, path_row.st_ino)
    if root_fd is not None:
        held_row = os.fstat(root_fd)
        if actual != (held_row.st_dev, held_row.st_ino):
            raise ValueError("selected state root changed during session selection")
    if expected_identity is not None and actual != expected_identity:
        raise ValueError("selected state root changed during session selection")


def _mounted_children(root: Path) -> set[Path]:
    mounts = set()
    for line in Path("/proc/self/mountinfo").read_text().splitlines():
        mount = Path(re.sub(r"\\([0-7]{3})", lambda match: chr(int(match[1], 8)), line.split()[4]))
        if mount != root and mount.is_relative_to(root):
            mounts.add(mount)
    return mounts


def _sync(path: Path) -> None:
    descriptor = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def _write(path: Path, value: dict) -> None:
    """One durable bounded marker, with no symlink following."""
    payload = (json.dumps(value, sort_keys=True, separators=(",", ":")) + "\n").encode()
    if len(payload) > 64 * 1024:
        raise ValueError("session metadata exceeds 64 KiB")
    temporary = path.with_name("." + path.name + ".next")
    # A crash's temporary file contains no owner evidence and is safe to replace.
    descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_NOFOLLOW, 0o600)
    with os.fdopen(descriptor, "wb") as output:
        output.write(payload)
        output.flush()
        os.fsync(output.fileno())
    if path.is_symlink():
        raise ValueError("symlinked session metadata")
    os.replace(temporary, path)
    _sync(path.parent)


def _read(path: Path) -> dict:
    descriptor = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(descriptor, "rb") as source:
        if not stat.S_ISREG(os.fstat(source.fileno()).st_mode):
            raise ValueError("session metadata is not a regular file")
        data = source.read(64 * 1024 + 1)
    if len(data) > 64 * 1024:
        raise ValueError("oversized session metadata")
    value = json.loads(data)
    if not isinstance(value, dict):
        raise ValueError("invalid session metadata")
    return value


def _directory(root: Path, name: str) -> Path:
    path = _safe_path(root / name, root)
    path.mkdir(exist_ok=True)
    if not path.is_dir() or path.stat().st_dev != root.stat().st_dev:
        raise ValueError("session directory is not on the state filesystem")
    _sync(root)
    return path


def _optional_int(value: object) -> bool:
    return value is None or type(value) is int


def _optional_count(value: object) -> bool:
    return value is None or (type(value) is int and value >= 0)


def _history_delivery_value(value: object) -> bool:
    """The stop's History delivery failure (its first typed cause), or None."""
    if value is None:
        return True
    if (not isinstance(value, dict)
            or set(value) != {"cause", "role", "error", "position", "expected_predecessor",
                              "received_predecessor", "forced_step"}
            or value["cause"] not in _HISTORY_DELIVERY_CAUSES
            or not all(_optional_count(value[name])
                       for name in ("position", "expected_predecessor", "received_predecessor"))):
        return False
    role, error, step = value["role"], value["error"], value["forced_step"]
    return ((role is None or (isinstance(role, str) and 1 <= len(role) <= 64))
            and (error is None or (isinstance(error, dict) and isinstance(error.get("code"), str)))
            and (step is None or (isinstance(step, str) and 1 <= len(step) <= 64)))


def _application_end_value(value: object) -> bool:
    """True for a ``manyforge.application_end.v2`` (or the previous build's v1) value."""
    if not isinstance(value, dict):
        return False
    members = {"schema_version", "ended_by", "process", "ended_at_wall"}
    if value.get("schema_version") == APPLICATION_END_SCHEMA:
        members.add("history_delivery")
    elif value.get("schema_version") != _APPLICATION_END_V1_SCHEMA:
        return False
    if (set(value) != members
            or ("history_delivery" in value and not _history_delivery_value(value["history_delivery"]))
            or value["ended_by"] not in _APPLICATION_ENDED_BY
            or not isinstance(value["ended_at_wall"], str)
            or len(value["ended_at_wall"]) > 64
            or not value["ended_at_wall"].endswith("Z")
            or datetime.fromisoformat(value["ended_at_wall"]).utcoffset() is None):
        return False
    # A process exit names its process; a lost host event stream may name the
    # execution host's exit its stop reaped (OD-518); every other end names none.
    process = value["process"]
    if process is None:
        return value["ended_by"] != "process_exit"
    stream_lost = value["ended_by"] == "execution_host_stream_lost"
    return ((value["ended_by"] == "process_exit" or stream_lost)
            and isinstance(process, dict)
            and set(process) == {"role", "pid", "exit_status", "signal", "core_dumped"}
            and isinstance(process["role"], str) and 1 <= len(process["role"]) <= 64
            and (not stream_lost or process["role"] == "execution_host")
            and type(process["pid"]) is int and process["pid"] > 0
            and _optional_int(process["exit_status"]) and _optional_int(process["signal"])
            and (process["exit_status"] is None) != (process["signal"] is None)
            and type(process["core_dumped"]) is bool)


def _utc_ns(text: str) -> str:
    """UTC nanoseconds since the epoch of a marker file's ISO-8601 time (with
    its offset; the files keep text). The report carries it as a decimal
    string, as every int64 above the I-JSON safe range is written."""
    delta = datetime.fromisoformat(text) - datetime(1970, 1, 1, tzinfo=timezone.utc)
    return str((delta.days * 86_400 + delta.seconds) * 1_000_000_000 + delta.microseconds * 1000)


def _read_pending_report(path: Path) -> dict:
    """A pending report file; one written by a 0.4.x launcher (ISO text in
    ``started_at_wall``, ``reported_at_wall`` and ``application_end.ended_at_wall``)
    is converted to the integer members once and rewritten."""
    value = _read(path)
    if "reported_at_wall" in value:
        end = value.get("application_end")
        value = {**{name: member for name, member in value.items()
                    if name not in ("started_at_wall", "reported_at_wall")},
                 "started_at_utc_ns": None if value["started_at_wall"] is None else _utc_ns(value["started_at_wall"]),
                 "reported_at_utc_ns": _utc_ns(value["reported_at_wall"]),
                 "application_end": _reported_application_end(end)}
        _write(path, value)
    return value


def _reported_application_end(value: dict | None) -> dict | None:
    """The application end as the report carries it: ``ended_at_utc_ns`` decimal-string
    nanoseconds in place of the file's ``ended_at_wall`` text."""
    if value is None:
        return None
    return {**{name: member for name, member in value.items() if name != "ended_at_wall"},
            "ended_at_utc_ns": _utc_ns(value["ended_at_wall"])}


def application_end(folder: Path) -> dict | None:
    """The run's application end as the Manager wrote it; None when absent or invalid."""
    try:
        value = _read(_safe_path(folder / APPLICATION_END_RELATIVE_PATH, folder))
        return value if _application_end_value(value) else None
    except (OSError, ValueError):
        return None


def _manager_exit_value(value: object) -> bool:
    return (isinstance(value, dict) and set(value) == {"exit_status", "signal"}
            and _optional_int(value["exit_status"]) and _optional_int(value["signal"]))


# The launcher's own facts, in the marker and the report only when there are
# any: why it could not start the application, the files it removed for room.
_LAUNCHER_FACTS = frozenset({"launch_failure", "removed_files"})
_MAXIMUM_NAMED_FILES = 64


def launch_failure(code: str, text: str) -> dict:
    """Why the launcher could not start (or keep) the application."""
    kept = cut_to_ceiling(text)
    return {"code": code, **({"external_text": {"text": kept.text, "cut": kept.cut}} if kept.text else {})}


class RemovedFiles:
    """What the launcher removed for room, until the session's report takes it:
    the first names, how many in all, and the last pass's warning."""

    def __init__(self) -> None:
        self.items: list[str] = []
        self.count = 0
        self.warning: str | None = None

    def add(self, deleted: tuple[str, ...], warning: str | None) -> None:
        self.items.extend(deleted[:_MAXIMUM_NAMED_FILES - len(self.items)])
        self.count += len(deleted)
        self.warning = warning or self.warning

    def value(self, earlier: object = None) -> dict | None:
        """These after ``earlier`` ones; None when there is nothing to say."""
        before = earlier if _removed_files_value(earlier) else {"items": [], "count": 0}
        count = before["count"] + self.count
        warning = self.warning or before.get("warning")
        if not count and not warning:
            return None
        items = [_launcher_text(item) for item in (before["items"] + self.items)[:_MAXIMUM_NAMED_FILES]]
        return {"items": items, "count": count, **({"warning": _launcher_text(warning)} if warning else {})}


def _launcher_text(text: str) -> str:
    # Names are paths below the root; the report's bound is 1 KiB a text.
    return unicodedata.normalize("NFC", text).encode("utf-8", "replace")[:512].decode("utf-8", "ignore")


def _launcher_text_value(value: object) -> bool:
    return isinstance(value, str) and 0 < len(value.encode("utf-8", "replace")) <= 1024


def _removed_files_value(value: object) -> bool:
    return (isinstance(value, dict) and set(value) - {"warning"} == {"items", "count"}
            and isinstance(value["items"], list) and len(value["items"]) <= _MAXIMUM_NAMED_FILES
            and all(_launcher_text_value(item) for item in value["items"])
            and type(value["count"]) is int and value["count"] >= len(value["items"])
            and ("warning" not in value or _launcher_text_value(value["warning"])))


def _launch_failure_value(value: object) -> bool:
    return (isinstance(value, dict) and set(value) - {"external_text"} == {"code"}
            and _launcher_text_value(value["code"])
            and ("external_text" not in value or isinstance(value["external_text"], dict)))


def _marker(folder: Path) -> dict | None:
    try:
        marker = _read(folder / "session.json")
        if (set(marker) - _LAUNCHER_FACTS != {"schema_version", "session_id", "started_at_wall", "disposition", "shutdown", "effects", "launcher_claimed", "previous_session", "process_boundary", "application_end", "manager_exit"}
                or marker.get("schema_version") != MARKER_SCHEMA
                or (marker["application_end"] is not None and not _application_end_value(marker["application_end"]))
                or (marker["manager_exit"] is not None and not _manager_exit_value(marker["manager_exit"]))
                or ("launch_failure" in marker and not _launch_failure_value(marker["launch_failure"]))
                or ("removed_files" in marker and not _removed_files_value(marker["removed_files"]))
                or not _ID.fullmatch(str(marker.get("session_id", "")))
                or marker.get("disposition") not in {"started", "stopped"}
                or marker.get("shutdown") not in {"unknown", "clean"}
                or marker.get("effects") not in {"unknown", "closed", "unresolved"}
                or type(marker.get("launcher_claimed")) is not bool
                or not isinstance(marker.get("started_at_wall"), str)
                or len(marker["started_at_wall"]) > 64
                or datetime.fromisoformat(marker["started_at_wall"]).utcoffset() is None
                or (marker.get("previous_session") is not None and not isinstance(marker.get("previous_session"), dict))):
            return None
        boundary = marker["process_boundary"]
        if (boundary != {"kind": "direct"}
                and (not isinstance(boundary, dict)
                     or set(boundary) != {"kind", "container_id"}
                     or boundary.get("kind") != "docker"
                     or (boundary.get("container_id") is not None
                         and re.fullmatch(r"[0-9a-f]{64}", str(boundary["container_id"])) is None))):
            return None
        return marker
    except (OSError, ValueError):
        return None


def older_marker_schema(folder: Path) -> str | None:
    """The marker format of ``folder``'s session when an older build wrote it, else None."""
    try:
        found = _read(folder / "session.json").get("schema_version")
    except (OSError, ValueError):
        return None
    if (not isinstance(found, str) or found == MARKER_SCHEMA
            or OLDER_MARKER_SCHEMA.fullmatch(found) is None):
        return None
    return found


def _seal_archive(folder: Path) -> None:
    """Remove write access without opening/checkpointing any archived database."""
    if any(mount == folder or mount.is_relative_to(folder) for mount in _mounted_children(folder.parent)):
        raise ValueError("mounted child in previous session; preserved")
    device = folder.stat(follow_symlinks=False).st_dev
    count = 0
    for _, directories, files, descriptor in os.fwalk(folder, topdown=False, follow_symlinks=False):
        count += 1
        if count > _MAX_SCAN_ENTRIES:
            raise ValueError("previous-session inventory is incomplete; preserved")
        for name in files:
            row = os.stat(name, dir_fd=descriptor, follow_symlinks=False)
            count += 1
            if count > _MAX_SCAN_ENTRIES or row.st_dev != device:
                raise ValueError("previous-session inventory is incomplete; preserved")
            if stat.S_ISREG(row.st_mode):
                if row.st_nlink != 1:
                    raise ValueError("multiply linked previous-session file; preserved")
                held = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=descriptor)
                try:
                    os.fchmod(held, stat.S_IMODE(row.st_mode) & ~0o222)
                finally:
                    os.close(held)
        os.fchmod(descriptor, stat.S_IMODE(os.fstat(descriptor).st_mode) & ~0o222)
        os.fsync(descriptor)


def _readonly_database(path: Path) -> sqlite3.Connection:
    """Never pretend immutable main contains an uncheckpointed WAL."""
    _safe_path(path, path.parent)
    row = path.stat(follow_symlinks=False)
    if not stat.S_ISREG(row.st_mode):
        raise ValueError("journal is not a regular file")
    for suffix in ("-wal", "-journal"):
        companion = path.with_name(path.name + suffix)
        if companion.is_symlink() or (companion.exists() and companion.stat().st_size):
            raise ValueError("uncheckpointed journal state is unknown")
    return sqlite3.connect(path.resolve().as_uri() + "?mode=ro&immutable=1", uri=True)


# The metadata table holding each writer's `records_lost` mark: records of
# that start were not written. Files of older versions have no such column.
_RECORDS_LOST_TABLES = {
    "manager/manager-bootstrap-journal.sqlite3": "bootstrap_journal_metadata",
    "manager/manager-apply-journal.sqlite3": "apply_journal_metadata",
    "manager/active-bundle-publication.sqlite3": "publication_store_metadata",
    "execution-state/operation-journal.sqlite3": "journal_metadata",
}
_INCOMPLETE_REASON = " (some records of that start could not be written)"


def _effect_observations(folder: Path) -> tuple[str, list[str], list[str], list[str]]:
    """Bounded scalar diagnostics only; never decode opaque owner formats.

    Unknown formats
    and missing/native-WAL evidence remain unknown, independently of shutdown.
    The schema version is the journal's own metadata (user_version); it is
    read, not pinned. A predicate that does not
    fit the journal's layout fails and leaves that family unknown. A family
    whose writer marked a file `records_lost` is incomplete: unknown, and its
    unfinished items are not reported as unresolved.
    """
    unknown, unresolved, incomplete = [], [], []
    sources = [
        # Journal schema 22: no disposition, reconciliation or Stop
        # surveillance columns. An unfinished Stop is an accepted Stop event
        # with no completion row whose ring record was not yet overwritten
        # (more than request_capacity newer events finish it for good). A held
        # claim is a cell_claim_acquired row with no cell_claim_released row of
        # the same claim_generation, in either order.
        ("kernel_operation", "execution-state/operation-journal.sqlite3", 0x4D46454A, [
            "SELECT 1 FROM operation_snapshots WHERE state NOT IN ('completed','stopped','failed','interrupted','intervention_required','cancelled_pre_dispatch') LIMIT 1",
            "SELECT 1 FROM journal_records a WHERE a.record_kind='cell_claim_acquired' AND NOT EXISTS (SELECT 1 FROM journal_records r WHERE r.record_kind='cell_claim_released' AND json_extract(r.payload_json,'$.claim_generation')=json_extract(a.payload_json,'$.claim_generation')) LIMIT 1",
            "SELECT 1 FROM journal_records a WHERE a.record_kind='stop_event_accepted' AND NOT EXISTS (SELECT 1 FROM journal_records c WHERE c.record_kind='stop_event_completed' AND c.stop_event_id=a.stop_event_id) AND a.stop_event_id > (SELECT MAX(stop_event_id) FROM journal_records) - (SELECT request_capacity FROM journal_metadata) LIMIT 1",
        ], []),
        ("manager", "manager/manager-bootstrap-journal.sqlite3", 1296450122, [
            "SELECT 1 FROM manager_bootstrap_intents i LEFT JOIN manager_bootstrap_accepted_targets t USING(bootstrap_id,bootstrap_generation) WHERE t.bootstrap_id IS NULL LIMIT 1",
        ], ["manager_bootstrap_intents"]),
        ("manager", "manager/manager-apply-journal.sqlite3", 1296450128, [
            "SELECT 1 FROM manager_apply_intents i LEFT JOIN manager_apply_terminal_outcomes t USING(apply_id,apply_generation) WHERE t.apply_id IS NULL LIMIT 1",
            "SELECT 1 FROM manager_apply_terminal_outcomes WHERE outcome_state='unknown_effect' OR effect_disposition='unknown' LIMIT 1",
        ], ["manager_apply_intents"]),
        ("manager", "manager/active-bundle-publication.sqlite3", 1296449872, [], ["active_bundle_publication_receipts"]),
    ]
    for family, relative, application, queries, opaque in sources:
        path = folder / relative
        try:
            _safe_path(path, folder)
            with closing(_readonly_database(path)) as database:
                if database.execute("PRAGMA quick_check").fetchall() != [("ok",)]:
                    raise ValueError("journal integrity unknown")
                if database.execute("PRAGMA foreign_key_check").fetchone() is not None:
                    raise ValueError("journal references unknown")
                if application is not None and (database.execute("PRAGMA application_id").fetchone() != (application,) or database.execute("PRAGMA user_version").fetchone()[0] < 1):
                    raise ValueError("unformatted journal schema")
                for query in queries:
                    if database.execute(query).fetchone() is not None:
                        unresolved.append(family)
                if any(database.execute("SELECT 1 FROM " + table + " LIMIT 1").fetchone() is not None for table in opaque):
                    unknown.append(family)
                if family == "kernel_operation":
                    # The journal names its start once (schema 22); a journal
                    # no start opened is unknown evidence.
                    starts = database.execute("SELECT application_start_id FROM journal_metadata").fetchall()
                    if len(starts) != 1 or not isinstance(starts[0][0], str) or re.fullmatch(r"[0-9a-f]{16}", starts[0][0]) is None or starts[0][0] == "0" * 16:
                        unknown.append(family)
                table = _RECORDS_LOST_TABLES.get(relative)
                if (table is not None
                        and database.execute("SELECT 1 FROM pragma_table_info(?) WHERE name='records_lost'", (table,)).fetchone() is not None
                        and database.execute("SELECT 1 FROM " + table + " WHERE records_lost != 0 LIMIT 1").fetchone() is not None):
                    incomplete.append(family)
        except (OSError, ValueError, TypeError, sqlite3.Error):
            unknown.append(family)
    incomplete = sorted(set(incomplete))
    unknown = sorted(set(unknown) | set(incomplete))
    unresolved = sorted(set(unresolved) - set(incomplete))
    return ("unresolved" if unresolved else "unknown" if unknown else "closed", unknown, unresolved, incomplete)


def classify_effects(folder: Path) -> str:
    """No unresolved journal work is distinct from physical rest or admission."""
    return _effect_observations(folder)[0]


def _unfinished_operations(root: Path, folder: Path) -> tuple[list[int], int, str] | None:
    """The previous run's unfinished operations: first ids, count and start (BS 4.4).

    Read from a copy of the run's Kernel journal and its WAL, opened normally
    so SQLite replays the WAL; the copy is deleted after the read. The start is
    the journal's own (``journal_metadata.application_start_id``); History
    files the report under it. This is a record for the operator, not
    recovery: nothing is adopted. None when the journal is absent or cannot be
    read, or names no start.
    """
    journal = folder / "execution-state/operation-journal.sqlite3"
    try:
        _safe_path(journal, folder)
        if not stat.S_ISREG(journal.stat(follow_symlinks=False).st_mode):
            return None
    except (OSError, ValueError):
        return None
    unfinished = f"state NOT IN ({','.join('?' * len(_TERMINAL_OPERATION_STATES))})"
    # The scratch copy lives beside the reports, never at the root, so a copy
    # left by a crash is not an unknown state-root entry.
    with tempfile.TemporaryDirectory(prefix=".journal-copy.", dir=_directory(root, "session-reports")) as scratch:
        copy = Path(scratch) / journal.name
        try:
            shutil.copyfile(journal, copy, follow_symlinks=False)
            wal = journal.with_name(journal.name + "-wal")
            if wal.exists() and not wal.is_symlink():
                shutil.copyfile(wal, copy.with_name(copy.name + "-wal"), follow_symlinks=False)
            with closing(sqlite3.connect(copy)) as database:
                rows = database.execute(
                    f"SELECT operation_id FROM operation_snapshots WHERE {unfinished} "
                    "ORDER BY operation_id LIMIT ?",
                    (*_TERMINAL_OPERATION_STATES, MAXIMUM_REPORTED_OPERATIONS)).fetchall()
                count = database.execute(
                    f"SELECT count(*) FROM operation_snapshots WHERE {unfinished}",
                    _TERMINAL_OPERATION_STATES).fetchone()[0]
                starts = database.execute("SELECT application_start_id FROM journal_metadata").fetchall()
        except (OSError, sqlite3.Error):
            return None
    if (len(starts) != 1 or not isinstance(starts[0][0], str)
            or re.fullmatch(r"[0-9a-f]{16}", starts[0][0]) is None or starts[0][0] == "0" * 16):
        return None
    return [int(row[0]) for row in rows], int(count), starts[0][0]


def _launcher_facts(marker: dict | None, removed: RemovedFiles | None) -> dict:
    """The report's launcher members: how the Manager itself ended, why the
    start failed, the files removed during that session and since."""
    marker = marker or {}
    exited = marker.get("manager_exit")
    facts = {
        "manager_exit": exited if exited and any(value is not None for value in exited.values()) else None,
        "launch_failure": marker.get("launch_failure"),
        "removed_files": (removed or RemovedFiles()).value(marker.get("removed_files")),
    }
    return {name: value for name, value in facts.items() if value is not None}


def _report(root: Path, identity: str, marker: dict | None, removed: RemovedFiles | None = None) -> dict:
    shutdown = "clean" if marker and marker.get("disposition") == "stopped" and marker.get("shutdown") == "clean" else "unknown"
    source = _safe_path(root / "previous-runs" / identity, root)
    if not source.exists():
        source = root / "current"
    effects, unknown, unresolved, incomplete = _effect_observations(source) if marker is not None else ("unknown", list(JOURNAL_FAMILIES), [], [])
    operations = _unfinished_operations(root, source) if marker is not None else None
    # A session of an older build, archived at the upgrade: its marker is not
    # trusted, so its shutdown stays unknown; the report names its format.
    older = older_marker_schema(source) if marker is None else None
    message = (f"Previous ManyForge session {identity}: effects are {effects}"
               + ("; shutdown was unclean or could not be verified." if shutdown != "clean" else "; owned processes stopped normally.")
               + (f" It ran an older build (marker {older}) and was archived to previous-runs/{identity}"
                  " at the upgrade." if older else "")
               + " The new cell is empty; no previous state was adopted or replayed."
               + (" Unresolved journal families: " + ", ".join(unresolved) + "." if unresolved else "")
               + (" Unknown journal families: " + ", ".join(family + (_INCOMPLETE_REASON if family in incomplete else "") for family in unknown) + "." if unknown else "")
               + ((f" {operations[1]} operations have no final record and are marked host_replaced; the records of that"
                   " start are incomplete, so some of them may have finished."
                   if "kernel_operation" in incomplete
                   else f" {operations[1]} unfinished operations are marked host_replaced.")
                  if operations and operations[1] else "")
               + " Previous journal events may be absent from History.")
    legacy_message = message + " All previous journals are kept for investigation."
    value = {
        "schema_version": REPORT_SCHEMA,
        "session_id": identity,
        "archive_relative_path": "previous-runs/" + identity,
        "shutdown": shutdown,
        "effects": effects,
        "history_coverage": "not_imported",
        "journal_families": list(JOURNAL_FAMILIES),
        "message": (message + " Up to five previous runs (2 GiB in total) are normally kept; "
                    "copy any journals you want to retain."),
        # Unknown (null) when the run's Kernel journal could not be read.
        "unfinished_operations": None if operations is None else [
            {"operation_id": operation_id, "disposition": "host_replaced"}
            for operation_id in operations[0]],
        "unfinished_operation_count": None if operations is None else operations[1],
        # The start this report describes (null with the operations).
        "application_start_id": None if operations is None else operations[2],
        # How the application ended, as the Manager recorded it (null when it
        # wrote no record: it failed internally or was killed).
        "application_end": _reported_application_end(application_end(source)),
        # The marker format of an older build's session archived at an
        # upgrade (null otherwise).
        "archived_older_marker": older,
        # The previous session's start (null when its marker is unreadable),
        # at which History files this report, and when this report was written.
        "started_at_utc_ns": _utc_ns(marker["started_at_wall"]) if marker is not None else None,
        "reported_at_utc_ns": str(time.time_ns()),
    }
    facts = _launcher_facts(marker, removed)
    reports = _directory(root, "session-reports")
    completed = reports / (identity + ".json")
    pending = _directory(reports, "pending") / (identity + ".json")
    existing = completed if completed.exists() or completed.is_symlink() else pending
    if existing.exists() or existing.is_symlink():
        recorded = _read_pending_report(existing) if existing == pending else _read(existing)
        # The report time is when the report was first written.
        value["reported_at_utc_ns"] = recorded.get("reported_at_utc_ns")
        # An interrupted selection can contain the exact old report text.
        # Keep that report byte-for-byte so the durable selection still matches.
        legacy = dict(value, message=legacy_message)
        # The launcher's members stay as first written: files removed since
        # then, or a report of a launcher without them, are no conflict.
        archived = {name: member for name, member in recorded.items() if name not in (*_LAUNCHER_FACTS, "manager_exit")}
        if archived != value and archived != legacy:
            raise ValueError("recorded previous-session report conflicts with its archive; preserved")
        value = recorded
    else:
        value.update(facts)
        _write(pending, value)
    return value


def _check_root_entries(root: Path, stable: frozenset[str]) -> None:
    """Refuse a root holding anything besides its own kept and session entries."""
    unknown = set(os.listdir(root)) - stable - SESSION_ENTRIES
    # Only our exact atomic-write leftovers are recognized.
    unknown -= _ROOT_TEMPORARIES
    if unknown:
        raise ValueError("unknown state-root entries preserved; refusing session switch: " + ", ".join(sorted(unknown)[:20]))


def _finish_selection(root: Path, plan: dict) -> dict:
    marker = plan.get("marker")
    archive_id = plan.get("archive_id")
    if (plan.get("schema_version") != SELECTION_SCHEMA
            or not isinstance(marker, dict)
            or not _ID.fullmatch(str(marker.get("session_id", "")))
            or (archive_id is not None and not _ID.fullmatch(str(archive_id)))):
        raise ValueError("partial session selection is unknown; preserved")
    current = root / "current"
    if archive_id is not None:
        previous = _directory(root, "previous-runs")
        archived = _safe_path(previous / archive_id, root)
        if not archived.exists():
            if not current.is_dir() or (_marker(current) or {}).get("session_id") == marker["session_id"]:
                raise ValueError("partial session selection lost its source; preserved")
            if any(mount == current or mount.is_relative_to(current) for mount in _mounted_children(root)):
                raise ValueError("mounted child in current session; preserved")
            os.rename(_safe_path(current, root), archived)
            _sync(previous)
            _sync(root)
        elif current.exists() and (_marker(current) or {}).get("session_id") != marker["session_id"]:
            # A newly created but not yet marked current is safe to finish only
            # when it has no owner data. Its exact intended identity is durable.
            if set(os.listdir(current)) - {".session.json.next"}:
                raise ValueError("conflicting partial session selection; preserved")
        report = _report(root, archive_id, _marker(archived))
        if marker.get("previous_session") != report:
            raise ValueError("partial selection report identity changed; preserved")
        _seal_archive(archived)
    if not current.exists():
        _directory(root, "current")
    else:
        _safe_path(current, root)
    existing = _marker(current)
    if existing is not None:
        if existing != marker:
            raise ValueError("partial current marker conflicts with selection; preserved")
    else:
        if set(os.listdir(current)) - {".session.json.next"}:
            raise ValueError("unmarked current contains unknown data; preserved")
        _write(current / "session.json", marker)
    _sync(root)
    (root / ".session-selection.json").unlink()
    _sync(root)
    return marker


def prepare_session(root: Path, session_id: str, *, lock_fd: int,
                    stable_entries: frozenset[str],
                    process_boundary: dict | None = None,
                    locked_identity: tuple[int, int] | None = None,
                    removed: RemovedFiles | None = None) -> dict:
    """Select a fresh, empty current before any owner starts.

    ``stable_entries`` names the root's own kept entries besides the session
    entries; any other entry is preserved and refused. When ``locked_identity``
    is given, the host launcher holds the root flock on that ``(st_dev, st_ino)``
    and this helper verifies the identity without taking a second lock.
    ``removed``: what was removed for room just before; the previous session's
    report names it.
    """
    if not _ID.fullmatch(session_id):
        raise ValueError("invalid session identity")
    root = _safe_path(root)
    _check_root_identity(root, lock_fd, expected_identity=locked_identity)
    if locked_identity is None:
        fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    selected_archive = _safe_path(root / "previous-runs" / session_id, root)
    if selected_archive.exists() or selected_archive.is_symlink():
        raise ValueError("session identity already names a previous session; preserved")
    _directory(_directory(root, "session-reports"), "pending")
    selection = root / ".session-selection.json"
    if selection.exists():
        _finish_selection(root, _read(selection))
    _check_root_entries(root, stable_entries)
    report = None
    archive_id = None
    if (root / "current").exists() or (root / "current").is_symlink():
        current = _safe_path(root / "current", root)
        marker = _marker(current)
        if marker and marker["session_id"] == session_id:
            raise ValueError("session identity has already been selected; preserved")
        archive_id = marker["session_id"] if marker else uuid.uuid4().hex
        previous = _directory(root, "previous-runs")
        if (previous / archive_id).exists() or (previous / archive_id).is_symlink():
            raise ValueError("previous session archive already exists; preserved")
        report = _report(root, archive_id, marker, removed)
    marker = {"schema_version": MARKER_SCHEMA, "session_id": session_id,
              "started_at_wall": datetime.now(timezone.utc).isoformat(),
              "disposition": "started", "shutdown": "unknown", "effects": "unknown",
              "launcher_claimed": False, "previous_session": report,
              "process_boundary": process_boundary or {"kind": "direct"},
              "application_end": None, "manager_exit": None}
    plan = {"schema_version": SELECTION_SCHEMA,
            "archive_id": archive_id, "marker": marker}
    _write(selection, plan)
    return _finish_selection(root, plan)



def claim_selected(root: Path, marker: dict) -> dict:
    """Record that the launcher that selected ``marker`` owns its session."""
    claimed = dict(marker, launcher_claimed=True)
    _write(root / "current/session.json", claimed)
    return claimed


def record_stopped(root: Path, lock_fd: int, marker: dict, *, verified: bool,
                   manager_returncode: int | None, failure: dict | None = None,
                   removed: RemovedFiles | None = None) -> None:
    """Close the session marker after every application process exited.

    ``manager_returncode`` is the Manager's ``Popen.returncode`` (negative:
    the signal that ended it; None: it did not run or was not reaped). The
    marker also takes the application end the Manager wrote, if any,
    ``failure`` (:func:`launch_failure`) and the files ``removed`` while
    running, for the next start's report.
    """
    _check_root_identity(root, lock_fd)
    signaled = manager_returncode is not None and manager_returncode < 0
    stopped = dict(marker, disposition="stopped", shutdown="clean" if verified else "unknown",
                   effects=classify_effects(root / "current"),
                   application_end=application_end(root / "current"),
                   manager_exit={"exit_status": None if signaled else manager_returncode,
                                 "signal": -manager_returncode if signaled else None})
    files = removed.value() if removed is not None else None
    if failure is not None:
        stopped["launch_failure"] = failure
    if files is not None:
        stopped["removed_files"] = files
    _write(root / "current/session.json", stopped)


# Retention of previous runs (contract 1.14; BS 4.3, 4.8; Q6).
MAXIMUM_PREVIOUS_RUNS = 5
MAXIMUM_ARCHIVE_BYTES = 2 * 1024 ** 3
_MAX_DELETIONS = 8
_HISTORY_SUFFIXES = ("", "-wal", "-shm", "-journal", ".headless-owner.lock")
_HISTORY_VERSION = re.compile(r"history\.v([1-9][0-9]{0,8})\.sqlite3\Z")


def _open_relative_directory(root_fd: int, relative: Path) -> int:
    """Anchor every parent component to the held owner root, without symlinks."""
    current = os.dup(root_fd)
    try:
        for part in relative.parts:
            if part in ("..", "/"):
                raise ValueError("retained unit is outside the held state root")
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=current)
            os.close(current)
            current = child
        return current
    except BaseException:
        os.close(current)
        raise


def _allocated_bytes(root: Path, device: int, mounts: set[Path], seen: set[tuple[int, int]], root_fd: int) -> tuple[int, bool]:
    if any(mount == root or mount.is_relative_to(root) for mount in mounts):
        raise ValueError(f"mounted child in {root}; accounting incomplete")
    size, entries = 0, 0
    for _, directories, files, fd in os.fwalk(".", topdown=True, follow_symlinks=False, dir_fd=root_fd):
        for name in (".", *directories, *files):
            entries += 1
            if entries > _MAX_SCAN_ENTRIES:
                raise ValueError("retained-log accounting exceeds bounded scan")
            row = os.stat(name, dir_fd=fd, follow_symlinks=False)
            if row.st_dev != device:
                raise ValueError(f"cross-filesystem child in {root}; accounting incomplete")
            if stat.S_ISLNK(row.st_mode) and name in directories:
                directories.remove(name)
            identity = (row.st_dev, row.st_ino)
            if identity not in seen:
                seen.add(identity)
                size += row.st_blocks * 512
    return size, True



def _children(path: Path, warnings: list[str], label: str) -> list[Path]:
    children = []
    with os.scandir(path) as entries:
        for entry in entries:
            if len(children) == 1000:
                warnings.append(f"{label}: inventory incomplete (1001+ entries; 1000 observed, unseen 1+ protected; measured usage is a lower bound)")
                break
            children.append(path / entry.name)
    return children


def _safe_inventory_path(path: Path, root: Path, owner: Path, warnings: list[str]) -> bool:
    try:
        _safe_path(path, root)
        return True
    except ValueError:
        warnings.append(f"{owner / path.relative_to(root)}: symlink below the state root; protected, accounting incomplete (lower bound)")
        return False



def _session_metadata(path: Path) -> dict | None:
    """Read a session marker without following a symlink or an unbounded file."""
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        with os.fdopen(fd, "rb") as source:
            if not stat.S_ISREG(os.fstat(source.fileno()).st_mode):
                return None
            data = source.read(64 * 1024 + 1)
        if len(data) > 64 * 1024:
            return None
        value = json.loads(data)
        return value if isinstance(value, dict) else None
    except (OSError, ValueError):
        return None


def _session_order(folder: Path, row: os.stat_result) -> tuple[int, str]:
    marker = _session_metadata(folder / "session.json")
    if marker and marker.get("session_id") == folder.name:
        try:
            started = datetime.fromisoformat(marker["started_at_wall"])
            if started.utcoffset() is not None:
                return int(started.timestamp() * 1_000_000_000), folder.name
        except (KeyError, TypeError, ValueError, OverflowError):
            pass
    return row.st_mtime_ns, folder.name


def _remove_old_run(root: Path, root_fd: int, folder: Path,
                    before: os.stat_result) -> None:
    parent_fd = _open_relative_directory(root_fd, folder.relative_to(root).parent)
    try:
        if (os.fstat(parent_fd).st_dev != os.fstat(root_fd).st_dev or
                folder.parent in _mounted_children(root)):
            raise ValueError("mounted previous-runs during removal")
        row = os.stat(folder.name, dir_fd=parent_fd, follow_symlinks=False)
        if (row.st_dev, row.st_ino) != (before.st_dev, before.st_ino):
            raise ValueError("previous session changed before removal")
        if not shutil.rmtree.avoids_symlink_attacks:
            raise ValueError("platform cannot delete without following directory symlinks")
        unit_fd = os.open(folder.name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW,
                          dir_fd=parent_fd)
        try:
            held = os.fstat(unit_fd)
            if (held.st_dev, held.st_ino) != (before.st_dev, before.st_ino):
                raise ValueError("previous session changed during open")
            _allocated_bytes(folder, os.fstat(root_fd).st_dev,
                             _mounted_children(root), set(), unit_fd)
            # Archives are sealed read-only. Removing children requires write
            # permission on directories, not on the archived files.
            try:
                for _, _, _, fd in os.fwalk(".", topdown=False, follow_symlinks=False,
                                            dir_fd=unit_fd):
                    os.fchmod(fd, stat.S_IMODE(os.fstat(fd).st_mode) | stat.S_IWUSR | stat.S_IXUSR)
                shutil.rmtree(folder.name, dir_fd=parent_fd)
            except OSError:
                # If removal failed, leave any surviving archive sealed.
                for _, _, _, fd in os.fwalk(".", topdown=False, follow_symlinks=False,
                                            dir_fd=unit_fd):
                    os.fchmod(fd, stat.S_IMODE(os.fstat(fd).st_mode) & ~0o222)
                raise
        finally:
            os.close(unit_fd)
    finally:
        os.close(parent_fd)


def prune_previous_runs(root: Path, root_fd: int, *,
                        pressure: Callable[[int], bool] | None = None) -> tuple[tuple[str, ...], str | None]:
    """One bounded pass over previous runs, their reports and older History files.

    Keeps at most ``MAXIMUM_PREVIOUS_RUNS`` runs (one slot reserved for
    ``current/``) and at most ``MAXIMUM_ARCHIVE_BYTES`` of archived runs and
    older History files together, deleting oldest first; the newest run, the
    run the current session reports and the current History file are never
    deleted (contract 1.14; BS 4.3, 4.8; Q6). While ``pressure(freed_bytes)``
    is true (ManyForge's files above their share of the disk, or free space
    below the part that always stays free), the same units are deleted, oldest
    first, below those limits too. Returns (deleted, warning).
    """
    if (root / ".session-selection.json").exists() or (root / ".session-selection.json").is_symlink():
        return ((), "previous-run retention deferred during session selection")

    warnings: list[str] = []
    previous = _safe_path(root / "previous-runs", root)
    archives: list[tuple[Path, os.stat_result]] = []
    if previous.exists():
        if previous in _mounted_children(root):
            return ((), "previous-run retention deferred: mounted previous-runs")
        for folder in _children(previous, warnings, str(previous)):
            if _ID.fullmatch(folder.name) and _safe_inventory_path(folder, root, root, warnings):
                row = folder.stat(follow_symlinks=False)
                if stat.S_ISDIR(row.st_mode):
                    archives.append((folder, row))
    reports = _safe_path(root / "session-reports", root)
    finalized: list[tuple[Path, os.stat_result]] = []
    if reports.exists():
        if any(mount == reports or mount.is_relative_to(reports) for mount in _mounted_children(root)):
            return ((), "previous-run retention deferred: mounted session-reports")
        for report in _children(reports, warnings, str(reports)):
            if report.name.endswith(".json") and _ID.fullmatch(report.stem):
                row = report.stat(follow_symlinks=False)
                if stat.S_ISREG(row.st_mode):
                    finalized.append((report, row))
    if warnings:
        return ((), "; ".join(warnings))

    reserve = "current" in os.listdir(root)
    target = MAXIMUM_PREVIOUS_RUNS - int(reserve)
    excess_archives = max(0, len(archives) - target)
    excess_reports = max(0, len(finalized) - target)

    protected: set[str] = set()
    if archives:
        protected.add(max(archives, key=lambda item: _session_order(*item))[0].name)
    marker = _session_metadata(_safe_path(root / "current" / "session.json", root))
    if marker and isinstance(marker.get("previous_session"), dict):
        identity = marker["previous_session"].get("session_id")
        if isinstance(identity, str):
            protected.add(identity)
    pending = _safe_path(reports / "pending", root)
    if pending.exists():
        for entry in _children(pending, warnings, str(pending)):
            if entry.name.endswith(".json") and _ID.fullmatch(entry.stem):
                protected.add(entry.stem)
    if warnings:
        return ((), "; ".join(warnings))

    deleted: list[str] = []
    deleted_units = 0
    retained_archives = {folder.name for folder, _ in archives}

    def remove_report(report: Path, before: os.stat_result) -> None:
        parent_fd = _open_relative_directory(root_fd, report.relative_to(root).parent)
        try:
            if (os.fstat(parent_fd).st_dev != os.fstat(root_fd).st_dev or
                    any(mount == reports or mount.is_relative_to(reports)
                        for mount in _mounted_children(root))):
                raise ValueError("mounted session-reports during removal")
            row = os.stat(report.name, dir_fd=parent_fd, follow_symlinks=False)
            if not stat.S_ISREG(row.st_mode) or (row.st_dev, row.st_ino) != (before.st_dev, before.st_ino):
                raise ValueError("session report changed before removal")
            os.unlink(report.name, dir_fd=parent_fd)
        finally:
            os.close(parent_fd)
        deleted.append(str(report.relative_to(root)))

    try:
        for folder, row in sorted(archives, key=lambda item: _session_order(*item)):
            if not excess_archives or deleted_units == _MAX_DELETIONS:
                break
            if folder.name in protected:
                continue
            _check_root_identity(root, root_fd)
            _remove_old_run(root, root_fd, folder, row)
            retained_archives.remove(folder.name)
            deleted.append(str(folder.relative_to(root)))
            deleted_units += 1
            excess_archives -= 1
            for report, report_row in finalized[:]:
                if report.stem == folder.name:
                    remove_report(report, report_row)
                    finalized.remove((report, report_row))
                    excess_reports = max(0, excess_reports - 1)
                    break
        for report, row in sorted(finalized, key=lambda item: (item[1].st_mtime_ns, item[0].name)):
            if not excess_reports or deleted_units == _MAX_DELETIONS:
                break
            if report.stem in protected or report.stem in retained_archives:
                continue
            _check_root_identity(root, root_fd)
            remove_report(report, row)
            deleted_units += 1
            excess_reports -= 1
    except (OSError, ValueError) as error:
        return tuple(deleted), f"previous-run retention failed: {error}"
    if excess_archives or excess_reports:
        return tuple(deleted), "previous-run retention remains above its count limit"
    return _prune_previous_bytes(root, root_fd, archives, retained_archives, finalized,
                                 protected, deleted, deleted_units, remove_report, pressure)




def _older_history_files(root: Path, warnings: list[str]) -> list[tuple[tuple[int, str], list[Path], int]]:
    """Older History files beside the current one: (order, paths, bytes).

    The current file is the highest ``history/history.v<N>.sqlite3``; it is
    never listed. ``history.sqlite3`` (no version) is always older (BS 4.8).
    """
    history = root / "history"
    versions: dict[int, Path] = {}
    if _safe_inventory_path(history, root, root, warnings) and history.is_dir():
        for entry in _children(history, warnings, str(history)):
            match = _HISTORY_VERSION.fullmatch(entry.name)
            if match is not None:
                versions[int(match[1])] = entry
    current = max(versions, default=None)
    mains = [root / "history.sqlite3", history / "history.sqlite3",
             *(path for version, path in sorted(versions.items()) if version != current)]
    groups: list[tuple[tuple[int, str], list[Path], int]] = []
    for main in mains:
        if not _safe_inventory_path(main, root, root, warnings):
            continue
        try:
            main_row = main.stat(follow_symlinks=False)
        except FileNotFoundError:
            continue
        if not stat.S_ISREG(main_row.st_mode):
            continue
        paths, size = [], 0
        for suffix in _HISTORY_SUFFIXES:
            path = main.with_name(main.name + suffix)
            try:
                row = path.stat(follow_symlinks=False)
            except FileNotFoundError:
                continue
            if stat.S_ISREG(row.st_mode):
                paths.append(path)
                size += row.st_blocks * 512
        groups.append(((main_row.st_mtime_ns, str(main.relative_to(root))), paths, size))
    return groups


def _prune_previous_bytes(root, root_fd, archives, retained_archives, finalized, protected,
                          deleted, deleted_units, remove_report,
                          pressure=None) -> tuple[tuple[str, ...], str | None]:
    """The byte cap and the disk limits of the same pass: oldest first, across runs and History."""
    warnings: list[str] = []
    device = os.fstat(root_fd).st_dev
    mounts = _mounted_children(root)
    candidates: list[tuple[tuple[int, str], str, object, int]] = []
    total = 0
    try:
        for folder, row in archives:
            if folder.name not in retained_archives:
                continue
            unit_fd = _open_relative_directory(root_fd, folder.relative_to(root))
            try:
                size, _complete = _allocated_bytes(folder, device, mounts, set(), unit_fd)
            finally:
                os.close(unit_fd)
            total += size
            candidates.append((_session_order(folder, row), "run", (folder, row), size))
        for order, paths, size in _older_history_files(root, warnings):
            total += size
            candidates.append((order, "history", paths, size))
    except (OSError, ValueError) as error:
        return tuple(deleted), f"previous-run byte accounting unavailable: {error}"
    if warnings:
        return tuple(deleted), "; ".join(warnings)
    freed = 0
    try:
        for _order, kind, unit, size in sorted(candidates, key=lambda item: item[0]):
            if ((total <= MAXIMUM_ARCHIVE_BYTES and (pressure is None or not pressure(freed)))
                    or deleted_units == _MAX_DELETIONS):
                break
            _check_root_identity(root, root_fd)
            if kind == "run":
                folder, row = unit
                if folder.name in protected:
                    continue
                _remove_old_run(root, root_fd, folder, row)
                deleted.append(str(folder.relative_to(root)))
                for report, report_row in finalized[:]:
                    if report.stem == folder.name:
                        remove_report(report, report_row)
                        finalized.remove((report, report_row))
                        break
            else:
                for path in unit:
                    path.unlink()
                    deleted.append(str(path.relative_to(root)))
            total -= size
            freed += size
            deleted_units += 1
    except (OSError, ValueError) as error:
        return tuple(deleted), f"previous-run retention failed: {error}"
    if total > MAXIMUM_ARCHIVE_BYTES:
        return tuple(deleted), "previous-run retention remains above its byte limit"
    return tuple(deleted), None


# Disk limits (OD-215, OD-593). Each writer keeps a fixed byte budget, and a
# part of the disk always stays free. The floor below which ManyForge does
# not start (and the Headless API stops operation) is that part plus the
# machine's own minimum. Both launchers prune and check through
# the functions below.
DISK_SPACE_BELOW_FLOOR = "disk_space_below_floor"
# The Headless API's disk check leaves its stop at the floor plus this margin.
DISK_FLOOR_CLEAR_MARGIN_BYTES = 1_000_000_000
# Pruning while running: a sampling period of the launcher's wait loop, not a
# real-time bound.
DISK_PRUNE_PERIOD_SECONDS = 60.0


@dataclass(frozen=True)
class DiskLimits:
    """The disk settings, with their starting values."""

    # The space that always stays free, in bytes.
    min_free_bytes: int = 10_000_000_000
    # The space the machine itself needs besides ManyForge, in bytes; not
    # determined yet.
    machine_minimum_bytes: int = 0

    def __post_init__(self) -> None:
        if self.min_free_bytes < 0 or self.machine_minimum_bytes < 0:
            raise ValueError("free-space bytes must be nonnegative")

    @property
    def floor_bytes(self) -> int:
        return self.min_free_bytes + self.machine_minimum_bytes


# The site settings file (machine facts). The launchers read only its disk
# members, folders, `core_dumps`, `ros` and `client_origins`; the Manager and the
# execution host read the file themselves.
SITE_SETTINGS_SCHEMA = "manyforge.site.v4"
SITE_SETTINGS_MAX_BYTES = 1024 * 1024
_SITE_MEMBERS = frozenset({"schema", "device_addresses", "project_folders", "model_folders",
                           "disk_always_free_bytes", "disk_machine_minimum_bytes",
                           "core_dumps", "ros", "client_origins"})
# The largest integer a JSON number carries exactly.
_SITE_MAX_BYTES_VALUE = 2 ** 53 - 1


# The members a manyforge.site.v1 file cannot carry.
_SITE_VERSION_TWO_MEMBERS = ("disk_always_free_bytes", "disk_machine_minimum_bytes", "core_dumps")


def site_schema_has_disk_limits(schema: object) -> bool:
    """The one Python decision on which site settings schema lines are accepted.

    True when the schema carries the disk limits and ``core_dumps``. Decided
    exception: version 1 files carry neither and use the defaults.
    """
    if schema in ("manyforge.site.v2", "manyforge.site.v3", SITE_SETTINGS_SCHEMA):
        return True
    if schema == "manyforge.site.v1":
        return False
    raise ValueError("site settings schema must be manyforge.site.v4, v3, v2 or v1")


def site_client_origins(site: Mapping[str, object]) -> tuple[str, ...]:
    """The additional browser client origins, as written (none when absent).

    The C++ Manager validates each origin in full (site_settings.cpp) and
    Composer re-checks what it is handed; the launchers read the list, check
    its shape and pass it on.
    """
    if "client_origins" not in site:
        return ()
    origins = site["client_origins"]
    if site.get("schema") not in ("manyforge.site.v3", SITE_SETTINGS_SCHEMA):
        raise ValueError("site settings client_origins needs schema manyforge.site.v3 or later")
    if not isinstance(origins, list) or not all(isinstance(origin, str) for origin in origins):
        raise ValueError("site settings client_origins must be a list of origin strings")
    # The list reaches Composer as one comma-joined value: no entry may be
    # empty, padded or hold a comma, or the boundaries between entries are lost.
    for origin in origins:
        if not origin or origin != origin.strip() or "," in origin:
            raise ValueError("site settings client_origins entries must be exact origins "
                             "(no empty, padded or comma-containing entry)")
    return tuple(origins)


class RosDiscoverySettingsError(ValueError):
    """A `ros` refusal, typed as the Manager's: `path` names the member and
    `problem` the ProblemKind (error_details.fbs); the message is for logs."""

    code = "site_settings_ros_discovery_invalid"

    def __init__(self, message: str, *, path: str = "ros", problem: str = "invalid_value") -> None:
        super().__init__(message)
        self.path = path
        self.problem = problem

    def refusal_json(self) -> str:
        """The one typed startup refusal line (the canonical LinkError the Manager
        prints for the same code), read by the Isaac launcher."""

        return json.dumps(
            {"code": self.code, "details": {"problem": {"path": self.path, "problem": self.problem}},
             "producer": "workbench"},
            sort_keys=True, separators=(",", ":"))


# The site's `middleware` choices and the ROS middleware each one selects.
ROS_MIDDLEWARES = {"fast_dds": "rmw_fastrtps_cpp", "cyclone_dds": "rmw_cyclonedds_cpp",
                   "zenoh": "rmw_zenoh_cpp"}
ROS_DISCOVERY_CHOICES = ("this_host", "listed_hosts", "ros_default")
ROS_DOMAIN_MAX = 232


@dataclass(frozen=True)
class RosSetting:
    """The site's `ros` section, defaults filled in: fixed for a session.

    The shipped default is plain ROS (`ros_default`): it works out of the box,
    also with several machines; production cells restrict it (OD-672).
    `discovery_written`: the site file names `discovery` (the start-up line
    reminds otherwise)."""

    middleware: str = "fast_dds"
    domain_id: int = 0
    discovery: str = "ros_default"
    hosts: tuple[str, ...] = ()
    interface: str | None = None
    discovery_written: bool = field(default=False, compare=False)


def site_ros(site: Mapping[str, object]) -> RosSetting:
    """The `ros` section, as written, with its defaults.

    The C++ Manager is the one owner of the site document and validates it in
    full (site_settings.cpp), after the launcher has generated the session's
    ROS configuration; the launcher checks the shape it reads so that a wrong
    entry is refused before ROS starts. Host names and the interface are
    resolved by scripts/lib/ros_discovery.py.
    """
    ros = site.get("ros")
    if ros is None:
        return RosSetting()
    if site.get("schema") != SITE_SETTINGS_SCHEMA:
        raise RosDiscoverySettingsError(f"ros needs schema {SITE_SETTINGS_SCHEMA}", problem="not_allowed")
    if not isinstance(ros, dict):
        raise RosDiscoverySettingsError("ros must be an object", problem="wrong_type")
    for name in sorted(ros.keys() - {"middleware", "domain_id", "discovery", "hosts", "interface"}):
        raise RosDiscoverySettingsError(f"ros has the unknown member {name}", path=f"ros.{name}",
                                        problem="unknown_member")

    def choice(name: str, allowed, default: str) -> str:
        value = ros.get(name, default)
        if not isinstance(value, str):
            raise RosDiscoverySettingsError(f"ros.{name} must be text", path=f"ros.{name}",
                                            problem="wrong_type")
        if value not in allowed:
            raise RosDiscoverySettingsError(f"ros.{name} must be one of {', '.join(allowed)}",
                                            path=f"ros.{name}")
        return value

    middleware = choice("middleware", tuple(ROS_MIDDLEWARES), RosSetting.middleware)
    discovery = choice("discovery", ROS_DISCOVERY_CHOICES, RosSetting.discovery)
    domain = ros.get("domain_id", RosSetting.domain_id)
    if isinstance(domain, bool) or not isinstance(domain, (int, float)):
        raise RosDiscoverySettingsError("ros.domain_id must be an integer", path="ros.domain_id",
                                        problem="wrong_type")
    if not 0 <= domain <= ROS_DOMAIN_MAX or int(domain) != domain:
        raise RosDiscoverySettingsError(f"ros.domain_id must be an integer from 0 to {ROS_DOMAIN_MAX}",
                                        path="ros.domain_id", problem="out_of_range")
    if discovery != "listed_hosts":
        for name in ("hosts", "interface"):
            if name in ros:
                raise RosDiscoverySettingsError(f"ros.{name} is read only with discovery listed_hosts",
                                                path=f"ros.{name}", problem="not_allowed")
        return RosSetting(middleware, int(domain), discovery, discovery_written="discovery" in ros)
    hosts, interface = ros.get("hosts"), ros.get("interface")
    for name, value in (("hosts", hosts), ("interface", interface)):
        if value is None:
            raise RosDiscoverySettingsError(f"discovery listed_hosts needs ros.{name}", path=f"ros.{name}",
                                            problem="missing")
    if not isinstance(hosts, list) or not all(isinstance(host, str) for host in hosts):
        raise RosDiscoverySettingsError("ros.hosts must be a list of host names or addresses",
                                        path="ros.hosts", problem="wrong_type")
    if not hosts:
        raise RosDiscoverySettingsError("discovery listed_hosts needs at least one host", path="ros.hosts")
    # Written addresses: IPv4 or global IPv6, one family (scripts/lib/ros_discovery.py checks resolved names).
    addresses = []
    for host in hosts:
        try:
            addresses.append(ipaddress.ip_address(host))
        except ValueError:
            continue
    if (any(address.version == 6 and address.is_link_local for address in addresses)
            or len({address.version for address in addresses}) > 1):
        raise RosDiscoverySettingsError("ros.hosts must be IPv4 or global IPv6 addresses of one family",
                                        path="ros.hosts")
    if not isinstance(interface, str):
        raise RosDiscoverySettingsError("ros.interface must be an interface name", path="ros.interface",
                                        problem="wrong_type")
    return RosSetting(middleware, int(domain), discovery, tuple(hosts), interface, discovery_written=True)


def _site_integer(site: Mapping[str, object], name: str, low: int, high: int, default: int,
                  label: str | None = None) -> int:
    if name not in site:
        return default
    value = site[name]
    if (isinstance(value, bool) or not isinstance(value, (int, float))
            or (isinstance(value, float) and not value.is_integer()) or not low <= value <= high):
        raise ValueError(f"site settings {label or name} must be an integer from {low} to {high}")
    return int(value)


def site_folders(site: Mapping[str, object], member: str) -> list[str]:
    """Validate host path spelling here. Only the host launcher can check existence."""
    folders = site.get(member, [])
    if not isinstance(folders, list):
        raise ValueError(f"{member} must be a list of absolute host paths")
    label = "model" if member == "model_folders" else "project"
    seen: set[str] = set()
    for folder in folders:
        if not isinstance(folder, str) or not os.path.isabs(folder) or "\0" in folder:
            raise ValueError(f"{label} folder must be an existing absolute directory: {folder!r}")
        if folder in seen:
            raise ValueError(f"{member} repeats {folder!r}")
        seen.add(folder)
        name = os.path.basename(os.path.normpath(folder)) or "/"
        if ":" in folder or "," in name or name != name.strip():
            raise ValueError(
                f"unsupported {label} folder {folder!r}: paths cannot contain ':', "
                "and folder names cannot contain ',' or start or end with whitespace; rename the folder"
            )
    return folders


def _checked_site(site: object) -> dict:
    """A decoded site settings document whose schema line, members and ``core_dumps`` shape are valid."""
    if not isinstance(site, dict):
        raise ValueError("site settings must be a JSON object")
    unknown = site.keys() - _SITE_MEMBERS
    if unknown:
        raise ValueError(f"site settings has unknown fields: {', '.join(sorted(unknown))}")
    if not site_schema_has_disk_limits(site.get("schema")):
        for name in _SITE_VERSION_TWO_MEMBERS:
            if name in site:
                raise ValueError(f"site settings {name} needs schema manyforge.site.v2: change the first "
                                 "line's schema to manyforge.site.v2; no other change is needed")
    site_client_origins(site)
    if "model_folders" in site:
        if site["schema"] != SITE_SETTINGS_SCHEMA:
            raise ValueError("site settings model_folders needs schema manyforge.site.v4")
        site_folders(site, "model_folders")
    if "core_dumps" in site:
        core_dumps = site["core_dumps"]
        if (not isinstance(core_dumps, dict) or set(core_dumps) != {"enabled", "max_bytes"}
                or type(core_dumps["enabled"]) is not bool):
            raise ValueError("site settings core_dumps must be an object with exactly enabled "
                             "(true or false) and max_bytes")
        _site_integer(core_dumps, "max_bytes", 1, _SITE_MAX_BYTES_VALUE, 0, label="core_dumps.max_bytes")
    return site


def site_core_dump_limit(site: object) -> int:
    """The soft core-file size limit in bytes every ManyForge process starts with.

    ``core_dumps.max_bytes`` when ``core_dumps.enabled``; otherwise 0 (core
    dumps off). The spawn sites cap it at the hard limit, which they keep.
    """
    core_dumps = _checked_site(site).get("core_dumps")
    return int(core_dumps["max_bytes"]) if core_dumps is not None and core_dumps["enabled"] else 0


def site_disk_limits(site: object) -> DiskLimits:
    """The disk limits of a decoded site settings document; absent members take their default."""
    site = _checked_site(site)
    defaults = DiskLimits()
    return DiskLimits(
        _site_integer(site, "disk_always_free_bytes", 0, _SITE_MAX_BYTES_VALUE, defaults.min_free_bytes),
        _site_integer(site, "disk_machine_minimum_bytes", 0, _SITE_MAX_BYTES_VALUE,
                      defaults.machine_minimum_bytes))


def read_site_document(path: Path) -> dict:
    if not Path(path).is_absolute():
        raise ValueError("site settings path must be absolute")
    with open(path, "rb") as source:
        data = source.read(SITE_SETTINGS_MAX_BYTES + 1)
    if len(data) > SITE_SETTINGS_MAX_BYTES:
        raise ValueError("site settings file exceeds 1 MiB")
    try:
        site = json.loads(data)
    except ValueError as error:
        raise ValueError(f"site settings file must be JSON: {error}") from error
    return _checked_site(site)


def read_site_disk_limits(path: Path | None) -> DiskLimits:
    """The disk limits from the site settings file; without a file, the defaults."""
    return DiskLimits() if path is None else site_disk_limits(read_site_document(path))


def read_site_core_dump_limit(path: Path | None) -> int:
    """The core-file size limit from the site settings file, read once at start; 0 without a file."""
    return 0 if path is None else site_core_dump_limit(read_site_document(path))


@dataclass(frozen=True)
class DiskReading:
    total_bytes: int
    # Space available to an ordinary user (the root reserve excluded).
    free_bytes: int
    # None on a file system that counts no inodes (f_files == 0, e.g. btrfs).
    free_inodes: int | None = None


def read_disk(fd: int) -> DiskReading:
    row = os.fstatvfs(fd)
    return DiskReading(row.f_blocks * row.f_frsize, row.f_bavail * row.f_frsize,
                       row.f_favail if row.f_files else None)


def free_for_floor(reading: DiskReading) -> int:
    """Free space as the floor rule counts it: no free inode counts as none.

    The one rule of the launchers' start check and the Headless API's disk
    check (OD-215): below the floor when this is less than the floor.
    """
    return 0 if reading.free_inodes == 0 else reading.free_bytes


def _size_text(value: int, *, up: bool = False) -> str:
    tenths = (math.ceil if up else math.floor)(value / 100_000_000) / 10
    return f"{tenths:g} GB"


class DiskBelowFloor(Exception):
    """Free space (or free inodes) below the floor; typed for the launchers."""

    code = DISK_SPACE_BELOW_FLOOR

    def __init__(self, path: Path, free_bytes: int, limits: DiskLimits) -> None:
        super().__init__(
            f"Not started: the disk that holds {path} has {_size_text(free_bytes)} free. "
            f"ManyForge needs at least {_size_text(limits.floor_bytes)} free "
            f"({_size_text(limits.min_free_bytes)} plus {_size_text(limits.machine_minimum_bytes)} "
            f"for the machine). Free {_size_text(limits.floor_bytes - free_bytes, up=True)} and start again.")
        self.path = path
        self.free_bytes = free_bytes
        self.floor_bytes = limits.floor_bytes


def _disk_pressure(root: Path, root_fd: int, limits: DiskLimits,
                   reader: Callable[[int], DiskReading]) -> Callable[[int], bool]:
    """``over(freed_bytes)``: free space below the always-free minimum (read live each time)."""

    def over(freed: int) -> bool:
        return reader(root_fd).free_bytes < limits.min_free_bytes
    return over


def prune_own_files(root: Path, root_fd: int, limits: DiskLimits, *,
                    reader: Callable[[int], DiskReading] | None = None,
                    only_over_limit: bool = False) -> tuple[tuple[str, ...], str | None]:
    """One bounded pass of :func:`prune_previous_runs` under the disk limits.

    With ``only_over_limit`` (while running) nothing is deleted unless
    free space is below the minimum. Returns (deleted, warning).
    """
    over = _disk_pressure(root, root_fd, limits, reader or read_disk)
    if only_over_limit and not over(0):
        return (), None
    deleted, warning = prune_previous_runs(root, root_fd, pressure=over)
    return deleted, warning


def _log_pruning(deleted: tuple[str, ...], warning: str | None, limits: DiskLimits) -> None:
    for item in deleted:
        print(render_token("previous_run_removed", item=item, max_runs=MAXIMUM_PREVIOUS_RUNS,
                           max_gib=MAXIMUM_ARCHIVE_BYTES // 1024 ** 3,
                           min_free=_size_text(limits.min_free_bytes)),
              file=sys.stderr, flush=True)
    if warning:
        print(render_token("disk_pruning_warning", detail=warning[:4096]), file=sys.stderr, flush=True)


def check_disk_floor(root: Path, root_fd: int, limits: DiskLimits, *,
                     reader: Callable[[int], DiskReading] | None = None) -> None:
    """Raise DiskBelowFloor when a file system holding the records is below the floor.

    The records are under ``root`` (``current/``) and ``root/history``; each
    file system is read once. No free inode counts as no free space.
    """
    reader = reader or read_disk
    devices: set[int] = set()
    for path in (root, root / "history"):
        if path == root:
            fd = root_fd
        else:
            try:
                fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
            except FileNotFoundError:
                continue
        try:
            device = os.fstat(fd).st_dev
            if device in devices:
                continue
            devices.add(device)
            reading = reader(fd)
        finally:
            if fd != root_fd:
                os.close(fd)
        free = free_for_floor(reading)
        if free < limits.floor_bytes:
            raise DiskBelowFloor(path, free, limits)


def prepare_disk(root: Path, root_fd: int, limits: DiskLimits, *,
                 reader: Callable[[int], DiskReading] | None = None,
                 removed: RemovedFiles | None = None) -> None:
    """At start, before the session selection writes anything: prune, then check the floor."""
    deleted, warning = prune_own_files(root, root_fd, limits, reader=reader)
    if removed is not None:
        removed.add(deleted, warning)
    _log_pruning(deleted, warning, limits)
    check_disk_floor(root, root_fd, limits, reader=reader)


def prune_while_running(root: Path, root_fd: int, limits: DiskLimits, *,
                        reader: Callable[[int], DiskReading] | None = None,
                        removed: RemovedFiles | None = None) -> None:
    """The launcher's periodic pass; a failure is logged and never ends the run."""
    try:
        deleted, warning = prune_own_files(root, root_fd, limits, reader=reader, only_over_limit=True)
    except (OSError, ValueError) as error:
        deleted, warning = (), f"pass failed: {str(error)[:200]}"
    if removed is not None:
        removed.add(deleted, warning)
    _log_pruning(deleted, warning, limits)
