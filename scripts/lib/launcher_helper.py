"""Batched helper entrypoint run inside the ManyForge image container (OD-542).

Host bash invokes this module via ``docker run --rm --network none --read-only``
(at most one throwaway helper container per phase: ``start-prep``,
``stop-capture``, ``collect``, and rare failed-capture ``retained``) or via
``docker exec`` inside an already running ManyForge container
(``bind-container``, ``operator-status``, ``startup-progress``).

The host needs only Docker and bash; all Python helper logic runs on the image's
own Python interpreter against bind-mounted host paths at identical paths.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from scripts.lib import collect_bundle
from scripts.lib import export_retention
from scripts.lib import ros_discovery
from scripts.lib import startup_progress
from scripts.lib import workbench_session
from scripts.lib.export_retention import run_session


def _validate_site_project_folders(site_path: Path) -> tuple[list[str], list[str], str]:
    """Read site settings disk limits and project folders; return (folders, roots, mappings_json)."""
    try:
        if not os.path.isabs(str(site_path)):
            raise ValueError("site settings path must be absolute")
        site = run_session.read_site_document(site_path)
        run_session.site_disk_limits(site)
        folders = site.get("project_folders", [])
        if not isinstance(folders, list):
            raise ValueError("project_folders must be a list of absolute host paths")
        seen: set[str] = set()
        validated: list[str] = []
        roots: list[str] = []
        taken: set[str] = set()
        mappings: list[dict[str, str]] = []
        for folder in folders:
            if not isinstance(folder, str) or not os.path.isabs(folder):
                raise ValueError(f"project folder must be an existing absolute directory: {folder!r}")
            if folder in seen:
                raise ValueError(f"project_folders repeats {folder!r}")
            seen.add(folder)
            name = os.path.basename(os.path.normpath(folder)) or "/"
            if ":" in folder or "," in name or name != name.strip():
                raise ValueError(
                    f"unsupported project folder {folder!r}: paths cannot contain ':', "
                    "and folder names cannot contain ',' or start or end with whitespace; rename the folder"
                )
            project_root = f"/projects/{name}"
            suffix = 2
            while project_root in taken:
                project_root = f"/projects/{name}-{suffix}"
                suffix += 1
            taken.add(project_root)
            validated.append(folder)
            roots.append(project_root)
            mappings.append({"hostPath": folder, "containerPath": project_root})
        return validated, roots, json.dumps(mappings, separators=(",", ":"))
    except (OSError, ValueError, TypeError, AttributeError) as error:
        print(f"project_folder_invalid: {error}", file=sys.stderr)
        raise SystemExit(64)


def _check_overlapping_mounts(runtime_root: Path, rows: object) -> None:
    """Refuse if any live/paused/restarting container has an overlapping bind mount."""
    root = os.path.realpath(str(runtime_root))
    if not isinstance(rows, list):
        raise ValueError("container inspection is not a list")
    for row in rows:
        state = row.get("State") or {}
        if not any(state.get(key, False) for key in ("Running", "Paused", "Restarting")):
            continue
        for mount in row.get("Mounts") or ():
            if mount.get("Type") == "bind":
                source = os.path.realpath(mount["Source"])
                if os.path.commonpath((source, root)) in (source, root):
                    raise ValueError(
                        "Refusing overlapping live ManyForge state root: "
                        + root + " already bound by " + str(row["Id"])
                    )


def _read_blocks(stream) -> dict[str, bytes]:
    """Read ``<name> <byte_len>\\n<bytes>`` records until EOF (or a ``logs`` tail)."""
    blocks: dict[str, bytes] = {}
    while True:
        header = stream.readline()
        if not header:
            break
        parts = header.decode("ascii").strip().split(" ", 1)
        if len(parts) != 2:
            raise ValueError("malformed helper input header")
        name, raw_len = parts
        length = int(raw_len)
        if length < 0:
            raise ValueError(f"negative length for {name}")
        data = stream.read(length)
        if len(data) != length:
            raise ValueError(f"truncated helper input for {name}")
        blocks[name] = data
    return blocks


def _cmd_start_prep(args: argparse.Namespace) -> int:
    """One throwaway container for the start phase: site settings, overlap check, rotate, session prep."""
    try:
        blocks = _read_blocks(sys.stdin.buffer)
    except ValueError as error:
        print(f"Could not verify exclusive ManyForge state root: {error}", file=sys.stderr)
        return 69

    folders: list[str] = []
    roots: list[str] = []
    mappings_json = ""
    if args.site_settings is not None:
        folders, roots, mappings_json = _validate_site_project_folders(args.site_settings)

    if "running_inspect" in blocks and blocks["running_inspect"].strip():
        try:
            running_rows = json.loads(blocks["running_inspect"])
            _check_overlapping_mounts(args.runtime_root, running_rows)
        except (ValueError, TypeError, KeyError, OSError) as error:
            message = str(error)
            if not message.startswith("Refusing overlapping live ManyForge state root:"):
                message = "Could not verify exclusive ManyForge state root: " + message
            print(message, file=sys.stderr)
            return 69

    try:
        identity = workbench_session.parse_locked_identity(args.locked_identity)
    except ValueError as error:
        print("development_workbench_session_unavailable: " + str(error)[:1024], file=sys.stderr)
        return 69

    if args.rotate:
        try:
            policy = run_session.read_site_disk_limits(args.site_settings)
        except (OSError, ValueError) as error:
            result = export_retention.RetentionResult(warning=f"invalid retention site setting: {error}")
        else:
            result = export_retention.rotate_retained_logs(
                args.runtime_root, policy, default_roots=args.default_roots,
                locked_identity=identity,
            )
        for name in result.deleted:
            print(f"ManyForge removed oldest closed log/evidence unit: {name}", file=sys.stderr)
        if result.warning:
            print(f"WARNING ManyForge {result.warning}", file=sys.stderr)

    docker_state: dict[str, object] = {}
    if "all_container_ids" in blocks:
        docker_state["all_container_ids"] = [
            line for line in blocks["all_container_ids"].decode("utf-8", "replace").splitlines() if line
        ]
    if "prev_inspect_id" in blocks and "prev_inspect" in blocks:
        prev_id = blocks["prev_inspect_id"].decode("utf-8", "replace").strip()
        prev_raw = blocks["prev_inspect"].decode("utf-8", "replace")
        docker_state["inspected"] = {prev_id: prev_raw if prev_raw.strip() else None}
    if "older_session_id" in blocks and "older_session_live" in blocks:
        sid = blocks["older_session_id"].decode("utf-8", "replace").strip()
        live_raw = blocks["older_session_live"].decode("utf-8", "replace")
        if live_raw == "__FAIL__":
            docker_state["older_session_ids"] = {sid: None}
        else:
            docker_state["older_session_ids"] = {sid: [x for x in live_raw.splitlines() if x]}
        if "session_containers" in blocks:
            all_raw = blocks["session_containers"].decode("utf-8", "replace")
            docker_state["session_containers"] = {
                sid: None if all_raw == "__FAIL__" else [x for x in all_raw.splitlines() if x]}

    try:
        workbench_session.prepare_docker_session(
            args.runtime_root,
            args.session_id,
            locked_identity=identity,
            stopped_container_receipt=args.stopped_container_receipt,
            disk_limits=run_session.read_site_disk_limits(args.site_settings),
            docker_state=docker_state,
        )
        # The session's ROS folder exists before the container starter mounts it (the workbench fills it).
        (Path(args.runtime_root) / "current" / ros_discovery.FOLDER).mkdir()
    except (run_session.DiskBelowFloor, workbench_session.SessionMarkerOutdated) as error:
        print(f"{error.code}: {str(error)[:1024]}", file=sys.stderr)
        return 69
    except (OSError, ValueError) as error:
        print("development_workbench_session_unavailable: " + str(error)[:1024], file=sys.stderr)
        return 69

    # Emit NUL-delimited project records so host bash parses arbitrary paths without host python3:
    # record 0: mappings_json, then pairs of (host_folder, container_root).
    out = sys.stdout.buffer
    out.write(mappings_json.encode("utf-8") + b"\0")
    for folder, root_path in zip(folders, roots):
        out.write(os.fsencode(folder) + b"\0" + os.fsencode(root_path) + b"\0")
    out.flush()
    return 0


_LOGS_EOF_SENTINEL = b"\n__MANYFORGE_LOGS_EOF_OK__\n"


class _SentinelCheckingStream:
    """Wrap a binary stream, stripping the trailing EOF-OK sentinel if present."""

    def __init__(self, source) -> None:
        self._source = source
        self._buf = b""
        self._eof = False
        self.saw_ok = False

    def read(self, size: int = -1) -> bytes:
        if self._eof:
            return b""
        keep = len(_LOGS_EOF_SENTINEL)
        while not self._eof and (size < 0 or len(self._buf) < size + keep):
            chunk = self._source.read(65536 if size < 0 else max(65536, size))
            if not chunk:
                self._eof = True
                if self._buf.endswith(_LOGS_EOF_SENTINEL):
                    self.saw_ok = True
                    self._buf = self._buf[:-keep]
                out = self._buf
                self._buf = b""
                return out
            self._buf += chunk
        if size < 0:
            out = self._buf
            self._buf = b""
            return out
        emit = len(self._buf) - keep
        if emit <= 0:
            return b""
        take = min(size, emit)
        out = self._buf[:take]
        self._buf = self._buf[take:]
        return out


def _cmd_stop_capture(args: argparse.Namespace) -> int:
    """One throwaway container for the stop/capture phase.

    Stdin protocol:
      line 1: decimal byte length N of the stopped-container inspect JSON
      next N bytes: stopped-container inspect JSON (<= 65536 bytes)
      remaining bytes: ``docker logs --timestamps`` stream, followed by
      ``_LOGS_EOF_SENTINEL`` iff ``docker logs`` exited 0.
    """
    stdin = sys.stdin.buffer
    header = stdin.readline()
    try:
        inspect_len = int(header.strip())
        if inspect_len < 0 or inspect_len > 65536:
            raise ValueError("Stopped-container summary exceeds 64KB")
    except ValueError as error:
        print(f"Could not inspect the stopped-container capture: {error}", file=sys.stderr)
        return 69

    inspect_bytes = stdin.read(inspect_len)
    if len(inspect_bytes) != inspect_len:
        print("Could not inspect the stopped-container capture: truncated summary", file=sys.stderr)
        return 69

    try:
        summary = json.loads(inspect_bytes)
        state = summary.get("state") or {}
        if state.get("running") is not False or state.get("status") not in ("exited", "dead", "created"):
            raise ValueError("Container is no longer stopped")
    except (ValueError, TypeError, KeyError) as error:
        print(f"Could not inspect the stopped-container capture: {error}", file=sys.stderr)
        return 69

    evidence_root = args.state_root / "evidence"
    evidence_path = evidence_root / args.timestamp
    try:
        partial_path = export_retention.prepare_capture(
            evidence_root, args.timestamp, summary, state_root=args.state_root
        )
    except (OSError, ValueError, TypeError, AttributeError) as error:
        print(f"Could not prepare capture: {str(error)[:300]}", file=sys.stderr)
        return 69

    tail_path = partial_path / ".docker.log.next"
    log_stream = _SentinelCheckingStream(stdin)
    try:
        export_retention.capture_tail(log_stream, tail_path)
    except OSError as error:
        print(f"Could not write console tail: {str(error)[:300]}", file=sys.stderr)
        return 69

    if not log_stream.saw_ok:
        try:
            tail_path.unlink(missing_ok=True)
        except OSError:
            pass
        print(f"Could not copy container logs. Partial evidence: {partial_path}", file=sys.stderr)
        return 69

    try:
        os.replace(tail_path, partial_path / "docker.log")
    except OSError as error:
        print(f"Could not replace bounded console tail: {error}", file=sys.stderr)
        return 69

    if evidence_path.exists() or evidence_path.is_symlink():
        print(f"Could not finalize evidence folder: destination exists: {evidence_path}", file=sys.stderr)
        return 69
    try:
        os.rename(partial_path, evidence_path)
    except OSError as error:
        print(f"Could not finalize evidence folder: {error}", file=sys.stderr)
        return 69

    if args.rotate:
        try:
            policy = run_session.read_site_disk_limits(args.site_settings)
        except (OSError, ValueError) as error:
            result = export_retention.RetentionResult(warning=f"invalid retention site setting: {error}")
        else:
            result = export_retention.rotate_retained_logs(
                args.state_root, policy, default_roots=args.default_roots
            )
        for name in result.deleted:
            print(f"ManyForge removed oldest closed log/evidence unit: {name}", file=sys.stderr)
        if result.warning:
            print(f"WARNING ManyForge {result.warning}", file=sys.stderr)

    print(evidence_path)
    return 0


def _cmd_retained(args: argparse.Namespace) -> int:
    try:
        rows = json.load(sys.stdin)
        if not isinstance(rows, list):
            raise ValueError("incomplete stopped-container inventory")
        for identity, mounted in export_retention.retained_candidates(
            rows, args.workspace, args.current_id, args.legacy_evidence
        ):
            print(identity + " " + ("mounted" if mounted else "legacy"))
        return 0
    except (ValueError, TypeError, OSError) as error:
        print(f"WARNING ManyForge could not qualify retained containers: {str(error)[:300]}", file=sys.stderr)
        return 69


def _cmd_operator_status(args: argparse.Namespace) -> int:
    row = json.loads(args.inspect_json)
    workbench = json.loads(args.workbench_json)
    print(json.dumps({
        "container_id": row["Id"],
        "image_id": row["Image"],
        "labels": row["Config"].get("Labels") or {},
        "running": row["State"]["Running"],
        "workbench": workbench,
        "log_reference": "docker logs " + row["Id"],
    }, sort_keys=True, separators=(",", ":")))
    return 0


def _cmd_bind_container(args: argparse.Namespace) -> int:
    try:
        identity = workbench_session.parse_locked_identity(args.locked_identity)
        workbench_session.bind_container(
            args.root, args.session_id, args.container_id, locked_identity=identity
        )
        return 0
    except (OSError, ValueError) as error:
        print("development_workbench_session_unavailable: " + str(error)[:1024], file=sys.stderr)
        return 69


def _cmd_startup_progress(args: argparse.Namespace) -> int:
    return startup_progress.main()


def _cmd_collect(args: argparse.Namespace) -> int:
    return collect_bundle.main([str(args.runtime_root), *args.collect_args])


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="phase", required=True)

    sp = sub.add_parser("start-prep")
    sp.add_argument("--runtime-root", required=True, type=Path)
    sp.add_argument("--session-id", required=True)
    sp.add_argument("--locked-identity", required=True)
    sp.add_argument("--site-settings", type=Path)
    sp.add_argument("--default-roots", type=Path)
    sp.add_argument("--stopped-container-receipt", type=Path)
    sp.add_argument("--rotate", action="store_true")
    sp.set_defaults(func=_cmd_start_prep)

    sc = sub.add_parser("stop-capture")
    sc.add_argument("--state-root", required=True, type=Path)
    sc.add_argument("--timestamp", required=True)
    sc.add_argument("--default-roots", type=Path)
    sc.add_argument("--site-settings", type=Path)
    sc.add_argument("--rotate", action="store_true")
    sc.set_defaults(func=_cmd_stop_capture)

    rt = sub.add_parser("retained")
    rt.add_argument("workspace", type=Path)
    rt.add_argument("--current-id", required=True)
    rt.add_argument("--legacy-evidence", required=True, type=Path)
    rt.set_defaults(func=_cmd_retained)

    os_cmd = sub.add_parser("operator-status")
    os_cmd.add_argument("inspect_json")
    os_cmd.add_argument("workbench_json")
    os_cmd.set_defaults(func=_cmd_operator_status)

    bc = sub.add_parser("bind-container")
    bc.add_argument("root", type=Path)
    bc.add_argument("--session-id", required=True)
    bc.add_argument("--locked-identity", required=True)
    bc.add_argument("--container-id", required=True)
    bc.set_defaults(func=_cmd_bind_container)

    prog = sub.add_parser("startup-progress")
    prog.set_defaults(func=_cmd_startup_progress)

    col = sub.add_parser("collect")
    col.add_argument("runtime_root", type=Path)
    col.add_argument("collect_args", nargs=argparse.REMAINDER)
    col.set_defaults(func=_cmd_collect)

    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
