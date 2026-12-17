"""Export History rows as NDJSON, oldest first, and verify their hash chain.

``python -m manyforge_headless_api history export``: read-only. Over HTTP it
pages the existing full-row export route (``/api/execution/history/export``,
newest first, ``before_sequence``); from a History file
(``history/history.v<N>.sqlite3`` under the runtime state root) it reads the
rows with one ``SELECT`` and never writes beside the file. Both keep the
newest matching rows within ``--max-rows`` and write them oldest first. A
selection is one start, one Program run, one retention class
(``--retention-class change_log`` is the change log), one signal recording
(``--signal-recording-id``) or one failure capture (``--capture-id``).

The first line is the export header (``history_export``): the selection, the
chain verification of the written rows, the retention status the History
reported (what pruning removed) and, for a signal recording or a failure
capture, the Apply in force before it and the content digests it names. Each
following line is one JSON object: ``sequence``, ``application_start_id``,
``event`` (component, event id and type, severity, ``occurred_at_ns`` and
``occurred_at_wall`` (ISO-8601 text rendered from the stored UTC nanoseconds,
``unknown`` when the row has none), payload), ``clock_owner``,
``occurred_at_utc_ns``, ``wall_clock_regressed``, ``condition_severity``, the
row's ``persistence_digest`` and its hash-chain link (``chain_previous``,
``chain_digest``).

``python -m manyforge_headless_api history verify`` reads every retained row
(over HTTP or from a History file) and reports the chain: each row's own
hash, the link between rows that are neighbours in sequence, and the
sequence holes, which the pruning status either accounts for or does not.
The chain detects corruption and modification of retained rows. It is not
proof against someone who rewrites the whole file. A copy made from the file
without the application is not recorded by the application.

Only the standard library is imported at module level: the host-side bug
report bundle (``scripts/lib/collect_bundle.py``) loads this file by path and
uses its file mode without the API's dependencies.
"""

from __future__ import annotations

import argparse
from contextlib import contextmanager
from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone
import hashlib
import json
from pathlib import Path
import re
import shutil
import sqlite3
import sys
import tempfile
from typing import Any, BinaryIO, Callable, Iterator

DEFAULT_MAX_ROWS = 1_000_000
DEFAULT_HEADLESS_API_URL = "http://127.0.0.1:9010"
EXPORT_ROUTE = "/api/execution/history/export"
_START_ID = re.compile(r"[0-9a-f]{16}\Z")
_MAX_SAFE_INTEGER = 9_007_199_254_740_991
_FILE_BATCH_ROWS = 1000
HEADER_SCHEMA = "manyforge.history_export.v1"
VERIFY_SCHEMA = "manyforge.history_verify.v1"
CHAIN_FORMULA = "manyforge.history_chain.v1"
CHAIN_START = "sha256:" + "0" * 64
RETENTION_CLASSES = ("change_log", "events", "signal_recordings")
_CLASS_NUMBERS = {"change_log": (3,), "events": (0, 1, 2), "signal_recordings": (4,)}
_RECORDING_ID = re.compile(r"[0-9a-f]{16}-[1-9][0-9]{0,19}\Z")
_MAX_REPORTED = 16
_UTC_TEXT = re.compile(
    r"([0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2})(?:\.([0-9]{1,9}))?"
    r"(Z|[+-][0-9]{2}:[0-9]{2})\Z")


def utc_ns_text(value: int | str | None) -> str | None:
    """UTC nanoseconds since the epoch (an int, or its decimal text) as
    ``YYYY-MM-DDTHH:MM:SS.nnnnnnnnnZ``; ``None`` stays ``None``.

    The one rendering of a History time for REST and MCP: exact to the
    nanosecond, always nine fraction digits and ``Z``. It lives in this
    standard-library-only module so the bug report bundle can load it by path.
    """
    if value is None:
        return None
    nanoseconds = int(value)
    if nanoseconds < 0:
        raise ValueError("UTC nanoseconds must not be negative")
    seconds, fraction = divmod(nanoseconds, 1_000_000_000)
    moment = datetime(1970, 1, 1, tzinfo=timezone.utc) + timedelta(seconds=seconds)
    return f"{moment:%Y-%m-%dT%H:%M:%S}.{fraction:09d}Z"


# What a record without a valid UTC time (an old previous-session report) has
# always shown in its envelope ``occurred_at_wall``.
UNKNOWN_WALL = "unknown"

# Payload members that arrive as ``<name>_utc_ns`` and are published as
# ``<name>_wall``.
_WALL_MEMBERS = {
    f"{name}_utc_ns": f"{name}_wall"
    for name in (
        "started_at",
        "finished_at",
        "ended_at",
        "reported_at",
        "occurred_at",
        "at",
        "from",
        "to",
        "first_lost",
        "last_lost",
        "first_finished",
        "last_finished",
    )
}
_CLOCK_ANCHOR = "clock_anchor"
# The clock anchor's own time member.
_ANCHOR_MEMBERS = {**_WALL_MEMBERS, "utc_ns": "utc_wall"}


def published_payload(value: Any, *, event_type: str | None = None) -> Any:
    """A History payload with its UTC nanosecond members published as ``*_wall`` text."""

    if event_type == "program_node_attempt_finished" and isinstance(value, dict):
        attempt = value.get("attempt")
        if isinstance(attempt, dict) and "resolved_inputs" in attempt:
            # Values are opaque Program data. Their keys may spell the same
            # names as History timestamp members.
            inputs = attempt["resolved_inputs"]
            facts = {name: member for name, member in attempt.items() if name != "resolved_inputs"}
            published = _renamed({**value, "attempt": facts}, _WALL_MEMBERS)
            published["attempt"]["resolved_inputs"] = inputs
            return published
    return _renamed(value, _ANCHOR_MEMBERS if event_type == _CLOCK_ANCHOR else _WALL_MEMBERS)


def _renamed(value: Any, members: dict[str, str]) -> Any:
    if isinstance(value, dict):
        return {
            members.get(name, name): (
                utc_ns_text(member) if name in members else _renamed(member, members)
            )
            for name, member in value.items()
        }
    if isinstance(value, list):
        return [_renamed(item, members) for item in value]
    return value


def utc_text_ns(text: str) -> int:
    """The UTC nanoseconds of an ISO-8601 time with its offset, exact to the
    nanosecond (the Kernel's operation journal times are text)."""
    match = _UTC_TEXT.fullmatch(text)
    if match is None:
        raise ValueError(f"not an ISO-8601 time with an offset: {text!r}")
    whole, fraction, offset = match.groups()
    moment = datetime.fromisoformat(whole + ("+00:00" if offset == "Z" else offset))
    delta = moment - datetime(1970, 1, 1, tzinfo=timezone.utc)
    nanoseconds = ((delta.days * 86_400 + delta.seconds) * 1_000_000_000
                   + int((fraction or "").ljust(9, "0")))
    if nanoseconds < 0:
        raise ValueError("time is before the epoch")
    return nanoseconds


@dataclass(frozen=True)
class ExportResult:
    rows: int
    bytes: int
    # None when every matching row was written; else "max_rows" or "max_bytes".
    stopped_at: str | None


def chain_digest(previous: str, sequence: int, application_start_id: str, event_digest: str) -> str:
    """A row's own chain digest (store formula ``manyforge.history_chain.v1``)."""

    text = f"{CHAIN_FORMULA}\n{previous}\n{sequence}\n{application_start_id}\n{event_digest}"
    return "sha256:" + hashlib.sha256(text.encode()).hexdigest()


def persistence_digest(component: str, event_id: str, event_type: str, occurred_at_ns: int,
                       occurred_at_utc_ns: int | None, payload_json: str, severity: str) -> str:
    """The digest of a stored event's persistence form (HistorianPersistenceJson):
    the canonical object of its members, the payload text as stored."""

    def text(value: str) -> str:
        return json.dumps(value, ensure_ascii=False)

    def integer(value: int) -> str:
        # A nanosecond count beyond the safe integer range is decimal text.
        return str(value) if 0 <= value <= _MAX_SAFE_INTEGER else text(str(value))

    legacy = 0 <= occurred_at_ns <= _MAX_SAFE_INTEGER
    members = (
        ("component", text(component)), ("event_id", text(event_id)), ("event_type", text(event_type)),
        ("occurred_at_ns", integer(occurred_at_ns)),
        ("occurred_at_utc_ns", "null" if occurred_at_utc_ns is None else integer(occurred_at_utc_ns)),
        ("payload", payload_json),
        ("schema_version", text("manyforge.historian_event." + ("v1" if legacy else "v3"))),
        ("severity", text(severity)))
    body = "{" + ",".join(f'"{name}":{value}' for name, value in members) + "}"
    return "sha256:" + hashlib.sha256(body.encode()).hexdigest()


@dataclass
class ChainCheck:
    """The chain of the rows seen, newest first. A row is checked on its own
    (its stored digest is the formula over its link, start and event digest;
    a file row's event and payload digests are recomputed) and against its
    older neighbour when that is the next sequence. Neighbours that are not
    consecutive in sequence (rows pruned between them, or left out by the
    selection) cannot be linked and are counted."""

    rows: int = 0
    unchained: int = 0
    own_mismatches: list[int] = field(default_factory=list)
    own_mismatch_count: int = 0
    link_mismatches: list[int] = field(default_factory=list)
    link_mismatch_count: int = 0
    unlinked_neighbours: int = 0
    newest: int | None = None
    oldest: int | None = None
    _newer: dict | None = None

    def observe(self, row: dict) -> None:
        self.rows += 1
        sequence = row["sequence"]
        self.newest = sequence if self.newest is None else self.newest
        self.oldest = sequence
        link, digest = row.get("chain_previous"), row.get("chain_digest")
        if link is None or digest is None:
            self.unchained += 1
        else:
            event = row.get("persistence_digest", "")
            own = chain_digest(link, sequence, row.get("application_start_id", ""), event) == digest
            if row.get("_recomputed") not in (None, event) or row.get("_payload_ok") is False or not own:
                self.own_mismatch_count += 1
                if len(self.own_mismatches) < _MAX_REPORTED:
                    self.own_mismatches.append(sequence)
        if self._newer is not None:
            gap = self._newer["sequence"] - sequence
            if gap == 1:
                if (self._newer.get("chain_previous") is not None and digest is not None
                        and self._newer["chain_previous"] != digest):
                    self.link_mismatch_count += 1
                    if len(self.link_mismatches) < _MAX_REPORTED:
                        self.link_mismatches.append(self._newer["sequence"])
            else:
                self.unlinked_neighbours += 1
        self._newer = {"sequence": sequence, "chain_previous": row.get("chain_previous")}

    def report(self) -> dict[str, Any]:
        return {
            "formula": CHAIN_FORMULA,
            "rows": self.rows,
            "unchained_rows": self.unchained,
            "newest_sequence": self.newest,
            "oldest_sequence": self.oldest,
            "own_hash_mismatch_count": self.own_mismatch_count,
            "own_hash_mismatches": self.own_mismatches,
            "link_mismatch_count": self.link_mismatch_count,
            "link_mismatches": self.link_mismatches,
            "unlinked_neighbours": self.unlinked_neighbours,
        }


def _start_id(text: str) -> str:
    if _START_ID.fullmatch(text) is None or int(text, 16) == 0:
        raise argparse.ArgumentTypeError(
            "application start id must be 16 lowercase hex characters, not all zero")
    return text


def _program_run_id(text: str) -> int:
    if not text.isdigit() or not 0 < int(text) <= _MAX_SAFE_INTEGER:
        raise argparse.ArgumentTypeError("program run id must be a positive integer")
    return int(text)


def _utc_ns(text: str) -> int:
    """An ISO 8601 time with its UTC offset, e.g. ``2026-11-24T14:10:00Z``."""
    try:
        value = datetime.fromisoformat(text)
    except ValueError as error:
        raise argparse.ArgumentTypeError(str(error)) from error
    if value.utcoffset() is None:
        raise argparse.ArgumentTypeError("time must state its UTC offset, e.g. 2026-11-24T14:10:00Z")
    delta = value - datetime(1970, 1, 1, tzinfo=timezone.utc)
    return (delta.days * 86_400 + delta.seconds) * 1_000_000_000 + delta.microseconds * 1000


def _positive(text: str) -> int:
    value = int(text)
    if value < 1:
        raise argparse.ArgumentTypeError("must be at least 1")
    return value


def _recording_id(text: str) -> str:
    if _RECORDING_ID.fullmatch(text) is None:
        raise argparse.ArgumentTypeError(
            "signal recording id must be <16 lowercase hex>-<decimal counter>")
    return text


def _capture_id(text: str) -> int:
    if not text.isdigit() or not 0 < int(text) <= _MAX_SAFE_INTEGER:
        raise argparse.ArgumentTypeError("capture id must be a positive integer")
    return int(text)


def _add_source(parser: argparse.ArgumentParser) -> None:
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--headless-api-url", default=DEFAULT_HEADLESS_API_URL)
    source.add_argument("--history-file", type=Path,
                        help="a History file (history.v<N>.sqlite3), read without writing beside it")


def add_parser(subparsers: Any) -> argparse.ArgumentParser:
    """Add ``export`` and ``verify`` to the ``history`` command's subparsers."""
    verify = subparsers.add_parser(
        "verify", help="check the hash chain of every retained History row and account for the holes")
    _add_source(verify)
    parser = subparsers.add_parser(
        "export", help="write History rows (a start, a Program run, a retention class, a signal "
                       "recording or a failure capture) as NDJSON, oldest first, with their chain check")
    parser.add_argument("--application-start-id", type=_start_id)
    parser.add_argument(
        "--program-run-id", type=_program_run_id,
        help="one Program run; without --application-start-id over HTTP: of the current start")
    parser.add_argument("--retention-class", choices=RETENTION_CLASSES,
                        help="one class of rows: the change log, the events or the signal recordings")
    parser.add_argument("--signal-recording-id", type=_recording_id,
                        help="one signal recording: its header and every segment")
    parser.add_argument("--capture-id", type=_capture_id, help="one failure capture's protected rows")
    parser.add_argument("--since", type=_utc_ns, help="first recorded UTC time, ISO 8601 with offset")
    parser.add_argument("--until", type=_utc_ns, help="last recorded UTC time, ISO 8601 with offset")
    parser.add_argument("--out", type=Path, required=True, help="new NDJSON file")
    parser.add_argument("--max-rows", type=_positive, default=DEFAULT_MAX_ROWS)
    _add_source(parser)
    return parser


# ---------------------------------------------------------------------------
# File mode


@contextmanager
def open_readonly(path: Path) -> Iterator[sqlite3.Connection]:
    """Open an SQLite file without writing into its folder.

    A file without a write-ahead log is opened ``immutable``. With its log
    and shared index present (a live or interrupted writer) it is opened
    ``mode=ro``, which reads through them as a reader does. A log without its
    index is copied with the file into a temporary folder and read there.
    """
    path = path.resolve()
    wal = path.with_name(path.name + "-wal")
    shm = path.with_name(path.name + "-shm")
    if not path.is_file():
        raise FileNotFoundError(f"no SQLite file at {path}")
    if wal.exists() and shm.exists():
        connection = sqlite3.connect(path.as_uri() + "?mode=ro", uri=True)
        scratch = None
    elif wal.exists() and wal.stat().st_size:
        scratch = tempfile.TemporaryDirectory(prefix="manyforge-sqlite-copy.")
        copy = Path(scratch.name) / path.name
        shutil.copyfile(path, copy)
        shutil.copyfile(wal, copy.with_name(copy.name + "-wal"))
        connection = sqlite3.connect(copy)
    else:
        connection = sqlite3.connect(path.as_uri() + "?mode=ro&immutable=1", uri=True)
        scratch = None
    try:
        yield connection
    finally:
        connection.close()
        if scratch is not None:
            scratch.cleanup()


_FILE_COLUMNS = (
    "sequence, application_start_id, component, event_id, event_type, severity, occurred_at_ns, "
    "payload_json, clock_owner, occurred_at_utc_ns, wall_clock_regressed, "
    "condition_severity, payload_digest, event_digest, chain_previous, chain_digest")


def file_rows_newest_first(path: Path, *, application_start_id: str | None = None,
                           program_run_id: int | None = None, since_utc_ns: int | None = None,
                           until_utc_ns: int | None = None, retention_class: str | None = None,
                           signal_recording_id: str | None = None,
                           capture_id: int | None = None,
                           info: dict[str, Any] | None = None) -> Iterator[dict]:
    """The matching rows of one History file, newest first. ``info`` receives
    ``retention`` (what pruning removed, per class) when the first batch is
    read."""
    sql = f"SELECT {_FILE_COLUMNS} FROM historian_events WHERE 1=1"
    parameters: list[Any] = []
    if application_start_id is not None:
        sql += " AND application_start_id=?"
        parameters.append(application_start_id)
    if retention_class is not None:
        numbers = _CLASS_NUMBERS[retention_class]
        sql += f" AND retention_class IN ({','.join('?' * len(numbers))})"
        parameters.extend(numbers)
    if signal_recording_id is not None:
        sql += (" AND sequence IN (SELECT sequence FROM historian_event_keys"
                " WHERE kind='signal_recording_id' AND value=?)")
        parameters.append(signal_recording_id)
    if program_run_id is not None:
        # Program run numbers are keyed as decimal text (store format 7).
        sql += (" AND sequence IN (SELECT sequence FROM historian_event_keys"
                " WHERE kind='program_run_id' AND value=?)")
        parameters.append(str(program_run_id))
    if since_utc_ns is not None:
        sql += " AND occurred_at_utc_ns>=?"
        parameters.append(since_utc_ns)
    if until_utc_ns is not None:
        sql += " AND occurred_at_utc_ns<=?"
        parameters.append(until_utc_ns)
    sql += " AND sequence<? ORDER BY sequence DESC LIMIT ?"
    # Short read transactions, one per batch: a reader of the live file never
    # holds the writer's log from being reclaimed for the whole export.
    before = _MAX_SAFE_INTEGER + 1
    with open_readonly(path) as database:
        if capture_id is not None:
            capture = database.execute(
                "SELECT first_sequence, last_sequence FROM historian_captures WHERE capture_id=?",
                (capture_id,)).fetchone()
            if capture is None:
                raise ValueError(f"no failure capture {capture_id} in the file")
            sql += " AND sequence BETWEEN ? AND ?"
            parameters.extend(capture)
        if info is not None:
            info["retention"] = _file_retention(database)
        while True:
            batch = database.execute(sql, [*parameters, before, _FILE_BATCH_ROWS]).fetchall()
            if not batch:
                return
            before = batch[-1][0]
            yield from (_file_row(row) for row in batch)


def _file_retention(database: sqlite3.Connection) -> dict[str, Any]:
    names = ("routine", "important", "node_attempts", "change_log", "signal_recordings")
    return {"partitions": [
        {"partition": names[number], "pruned_count": str(count), "pruned_bytes": str(size),
         "last_pruned_sequence": None if last is None else str(last)}
        for number, count, size, last in database.execute(
            "SELECT partition, pruned_count, pruned_bytes, last_pruned_sequence "
            "FROM historian_retention ORDER BY partition")]}


def _file_row(row: tuple) -> dict:
    (sequence, start, component, event_id, event_type, severity, occurred_at_ns,
     payload_json, clock_owner, utc_ns, regressed, condition,
     payload_digest, event_digest, chain_previous, chain_digest_) = row
    return {
        "sequence": sequence,
        "application_start_id": start,
        "event": {
            "component": component,
            "event_id": event_id,
            "event_type": event_type,
            "occurred_at_ns": str(occurred_at_ns),
            "occurred_at_wall": UNKNOWN_WALL if utc_ns is None else utc_ns_text(utc_ns),
            "payload": published_payload(json.loads(payload_json), event_type=event_type),
            "severity": severity,
        },
        "clock_owner": clock_owner,
        "occurred_at_utc_ns": None if utc_ns is None else str(utc_ns),
        "wall_clock_regressed": bool(regressed),
        "condition_severity": condition,
        "persistence_digest": event_digest,
        "chain_previous": chain_previous,
        "chain_digest": chain_digest_,
        # Checked against the stored text, never written (see ``_line``).
        "_recomputed": persistence_digest(component, event_id, event_type, occurred_at_ns,
                                          utc_ns, payload_json, severity),
        "_payload_ok": "sha256:" + hashlib.sha256(payload_json.encode()).hexdigest() == payload_digest,
    }


# ---------------------------------------------------------------------------
# HTTP mode


def http_rows_newest_first(fetch: Callable[[list[tuple[str, str | int]]], dict], *,
                           application_start_id: str | None = None, program_run_id: int | None = None,
                           since_utc_ns: int | None = None, until_utc_ns: int | None = None,
                           retention_class: str | None = None, signal_recording_id: str | None = None,
                           capture_id: int | None = None,
                           info: dict[str, Any] | None = None) -> Iterator[dict]:
    """Page the export route with ``before_sequence`` until it is done.
    ``info`` receives ``retention`` (the History's pruning status) from the
    first page."""
    base: list[tuple[str, str | int]] = []
    if retention_class is not None:
        base.append(("retention_class", retention_class))
    if signal_recording_id is not None:
        base.append(("signal_recording_id", signal_recording_id))
    if capture_id is not None:
        base.append(("capture_id", capture_id))
    if application_start_id is not None:
        base.append(("application_start_id", application_start_id))
    if program_run_id is not None:
        base.append(("program_run_id", str(program_run_id)))
    if since_utc_ns is not None:
        base.append(("start_utc_ns", since_utc_ns))
    if until_utc_ns is not None:
        base.append(("end_utc_ns", until_utc_ns))
    before: int | None = None
    while True:
        page = fetch(base + ([("before_sequence", before)] if before is not None else []))
        if info is not None and before is None:
            info["retention"] = page.get("retention")
        yield from page["events"]
        if not page["truncated"]:
            return
        before = page["next_before_sequence"]


# ---------------------------------------------------------------------------
# Output


def _line(row: dict) -> bytes:
    # Members that start with an underscore are checks of the reader, not data.
    written = {name: value for name, value in row.items() if not name.startswith("_")}
    return (json.dumps(written, ensure_ascii=False, separators=(",", ":"), sort_keys=True) + "\n").encode()


def write_oldest_first(rows: Iterator[dict], output: BinaryIO, *, max_rows: int,
                       max_bytes: int | None = None, observe: Callable[[dict], None] | None = None,
                       header: Callable[[ExportResult], bytes] | None = None) -> ExportResult:
    """Write newest-first rows oldest first through a temporary spool file.

    Reading stops at ``max_rows`` rows or before the row that would pass
    ``max_bytes``; the newest rows read are the ones written. ``observe``
    sees each row that is written, newest first; ``header``, when given,
    returns the first line, made once the rows are known.
    """
    offsets: list[int] = []
    stopped = None
    with tempfile.TemporaryFile() as spool:
        for row in rows:
            if len(offsets) == max_rows:
                stopped = "max_rows"
                break
            line = _line(row)
            if max_bytes is not None and spool.tell() + len(line) > max_bytes:
                stopped = "max_bytes"
                break
            offsets.append(spool.tell())
            spool.write(line)
            if observe is not None:
                observe(row)
        end = spool.tell()
        written = 0
        if header is not None:
            first = header(ExportResult(len(offsets), end, stopped))
            output.write(first)
            written += len(first)
        for offset in reversed(offsets):
            spool.seek(offset)
            data = spool.read(end - offset)
            output.write(data)
            written += len(data)
            end = offset
    return ExportResult(len(offsets), written, stopped)


def _selection(args: argparse.Namespace) -> dict[str, Any]:
    return dict(application_start_id=args.application_start_id, program_run_id=args.program_run_id,
                since_utc_ns=args.since, until_utc_ns=args.until, retention_class=args.retention_class,
                signal_recording_id=args.signal_recording_id, capture_id=args.capture_id)


def _applies_before(rows: Iterator[dict], sequence: int) -> dict[str, Any] | None:
    """The newest Apply that put content in place before ``sequence``: its
    ``apply_finished`` row that did not fail, and the content digests it
    names (``after.content``)."""
    for row in rows:
        payload = row["event"]["payload"] if isinstance(row.get("event"), dict) else row["payload"]
        if row["sequence"] < sequence and payload.get("outcome") in ("succeeded", "unknown_effect"):
            content = payload.get("after", {}).get("content", [])
            return {"sequence": row["sequence"], "event_id": row["event"]["event_id"],
                    "apply_id": payload.get("apply_id"), "outcome": payload["outcome"],
                    "content": [{"content_digest": item["content_digest"], "role": item["role"]}
                                for item in content]}
    return None


def _file_applies(path: Path) -> Iterator[dict]:
    with open_readonly(path) as database:
        for sequence, event_id, payload in database.execute(
                "SELECT sequence, event_id, payload_json FROM historian_events "
                "WHERE event_type='apply_finished' ORDER BY sequence DESC"):
            yield {"sequence": sequence, "event": {"event_id": event_id, "payload": json.loads(payload)}}


def _http_applies(fetch: Callable[[list[tuple[str, str | int]]], dict], before: int) -> Iterator[dict]:
    cursor: int | None = before
    while cursor is not None:
        page = fetch([("event_types", "apply_finished"), ("retention_class", "change_log"),
                      ("before_sequence", cursor), ("limit", 32)])
        yield from page["events"]
        cursor = page["next_before_sequence"] if page["truncated"] else None


def run(args: argparse.Namespace) -> int:
    selection = _selection(args)
    chosen = {name: value for name, value in selection.items()
              if value is not None and name not in ("since_utc_ns", "until_utc_ns")}
    if args.since is not None and args.until is not None and args.since > args.until:
        print("history_export_invalid: --since is after --until", file=sys.stderr)
        return 64
    if not chosen:
        print("history_export_invalid: name --application-start-id, --program-run-id, --retention-class, "
              "--signal-recording-id or --capture-id", file=sys.stderr)
        return 64
    if args.history_file is not None and args.program_run_id is not None and args.application_start_id is None:
        print("history_export_invalid: --history-file with --program-run-id requires --application-start-id "
              "(Program run numbers restart at every start)", file=sys.stderr)
        return 64
    try:
        output = args.out.open("xb")
    except OSError as error:
        print(f"history_export_output_unavailable: {error}", file=sys.stderr)
        return 73
    info: dict[str, Any] = {}
    check = ChainCheck()
    with output:
        if args.history_file is not None:
            try:
                result = write_oldest_first(
                    file_rows_newest_first(args.history_file, info=info, **selection), output,
                    max_rows=args.max_rows, observe=check.observe,
                    header=lambda written: _header(args, selection, "file", written, check, info,
                                                   _incident_apply(args, None, check)))
            except (OSError, sqlite3.Error, ValueError) as error:
                args.out.unlink()
                print(f"history_export_file_unreadable: {args.history_file}: {error}", file=sys.stderr)
                return 66
        else:
            from .client import HeadlessClientError, HeadlessHttpClient

            try:
                with HeadlessHttpClient(args.headless_api_url, timeout_seconds=30.0) as client:
                    def fetch(params: list[tuple[str, str | int]]) -> dict:
                        return client.request("GET", EXPORT_ROUTE, params=params)

                    result = write_oldest_first(
                        http_rows_newest_first(fetch, info=info, **selection), output,
                        max_rows=args.max_rows, observe=check.observe,
                        header=lambda written: _header(args, selection, "http", written, check, info,
                                                       _incident_apply(args, fetch, check)))
            except HeadlessClientError as error:
                args.out.unlink()
                print(f"{error.code}: {error}", file=sys.stderr)
                return 69
    if result.stopped_at == "max_rows":
        print(f"History export stopped at --max-rows {args.max_rows}: {args.out} holds the newest "
              f"{result.rows} matching rows; narrow it with --since/--until or raise --max-rows",
              file=sys.stderr)
        return 0
    print(f"Wrote {result.rows} History rows to {args.out}", file=sys.stderr)
    return 0


def _incident_apply(args: argparse.Namespace, fetch: Callable | None, check: ChainCheck) -> dict | None:
    """For a signal recording or a failure capture: the Apply in force before
    its oldest row."""
    if (args.signal_recording_id is None and args.capture_id is None) or check.oldest is None:
        return None
    if args.history_file is not None:
        return _applies_before(_file_applies(args.history_file), check.oldest)
    return _applies_before(_http_applies(fetch, check.oldest), check.oldest)


def _header(args: argparse.Namespace, selection: dict[str, Any], source: str, written: ExportResult,
            check: ChainCheck, info: dict[str, Any], apply_in_force: dict | None) -> bytes:
    named = {name: value for name, value in selection.items() if value is not None}
    body: dict[str, Any] = {
        "schema_version": HEADER_SCHEMA,
        "source": source,
        "selection": named,
        "rows": written.rows,
        "stopped_at": written.stopped_at,
        "chain": check.report(),
        "retention": info.get("retention"),
    }
    if args.signal_recording_id is not None or args.capture_id is not None:
        body["apply_in_force"] = apply_in_force
    return _line({"history_export": body})


@dataclass
class _Holes:
    """Sequence holes among all retained rows, and what pruning accounts for."""

    gaps: int = 0
    missing: int = 0


def run_verify(args: argparse.Namespace) -> int:
    """``history verify``: the chain of every retained row, the holes against
    the pruning status. Exit 0 when nothing is wrong, 1 when a row or a link
    does not match or a hole is not accounted for, 66 or 69 when the source
    cannot be read."""
    check = ChainCheck()
    info: dict[str, Any] = {}
    holes = _Holes()

    def observe(row: dict) -> None:
        if check.oldest is not None and check.oldest - row["sequence"] > 1:
            holes.gaps += 1
            holes.missing += check.oldest - row["sequence"] - 1
        check.observe(row)

    try:
        if args.history_file is not None:
            for row in file_rows_newest_first(args.history_file, info=info):
                observe(row)
        else:
            from .client import HeadlessClientError, HeadlessHttpClient

            try:
                with HeadlessHttpClient(args.headless_api_url, timeout_seconds=30.0) as client:
                    for row in http_rows_newest_first(
                            lambda params: client.request("GET", EXPORT_ROUTE, params=params), info=info):
                        observe(row)
            except HeadlessClientError as error:
                print(f"{error.code}: {error}", file=sys.stderr)
                return 69
    except (OSError, sqlite3.Error, ValueError) as error:
        print(f"history_verify_file_unreadable: {args.history_file}: {error}", file=sys.stderr)
        return 66
    # Rows below the oldest retained one are missing too.
    missing = holes.missing + (0 if check.oldest is None else check.oldest - 1)
    partitions = (info.get("retention") or {}).get("partitions", [])
    pruned = sum(int(part["pruned_count"]) for part in partitions)
    unexplained = max(0, missing - pruned)
    report = {
        "schema_version": VERIFY_SCHEMA,
        "chain": check.report(),
        "holes": {"gaps": holes.gaps, "missing_rows": missing, "pruned_rows": pruned,
                  "unexplained_rows": unexplained},
        "retention": info.get("retention"),
    }
    print(json.dumps(report, ensure_ascii=False, indent=2, sort_keys=True))
    clean = (check.own_mismatch_count == 0 and check.link_mismatch_count == 0 and unexplained == 0
             and check.unchained == 0)
    return 0 if clean else 1


def main(argv: list[str] | None = None) -> int:
    """Run ``export`` alone (``python history_export.py export ...``)."""
    parser = argparse.ArgumentParser(prog="history")
    add_parser(parser.add_subparsers(dest="history_command", required=True))
    args = parser.parse_args(argv)
    return run_verify(args) if args.history_command == "verify" else run(args)


if __name__ == "__main__":
    raise SystemExit(main())
