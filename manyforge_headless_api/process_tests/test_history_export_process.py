"""Export real Manager History and verify the exported chain end to end."""

from __future__ import annotations

from collections.abc import Iterator
from contextlib import contextmanager
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import time
from typing import Any

from websockets.sync.client import connect

from manyforge_headless_api.client import HeadlessHttpClient
from manyforge_headless_api.control_protocol import CONTROL_PROTOCOL_VERSION
from manyforge_headless_api.history_export import ChainCheck
from manyforge_headless_api.process_tests.test_process_stack import _stack


_INCIDENT_ID = "history-export-process.viewer"


@contextmanager
def _reported_incident(base_url: str) -> Iterator[None]:
    with connect(
        base_url.replace("http://", "ws://", 1) + "/ws/control",
        open_timeout=2, close_timeout=1, proxy=None,
    ) as websocket:
        websocket.send(json.dumps({
            "schema_version": CONTROL_PROTOCOL_VERSION,
            "message_kind": "client_hello",
            "supported_versions": [CONTROL_PROTOCOL_VERSION],
            "client_incarnation": "history-export-process",
            "source_label": "native_qualification",
        }))
        hello = json.loads(websocket.recv(timeout=5))
        assert hello["message_kind"] == "server_hello", hello
        websocket.send(json.dumps({
            "message_kind": "client_incident",
            "control_session_number": hello["control_session_number"],
            "client_sequence": "1",
            "incident_id": _INCIDENT_ID,
            "incident_kind": "viewer_model_unavailable",
            "phase": "activated",
            "occurrence_count": 1,
            "maximum_delay_ns": None,
            "reason_code": "viewer_model_unavailable",
        }))
        yield


def _capture_with_incident(client: HeadlessHttpClient) -> tuple[str, int]:
    deadline = time.monotonic() + 8.0
    captures: list[dict[str, Any]] = []
    summaries: list[dict[str, Any]] = []
    while time.monotonic() < deadline:
        summaries = client.history(params=(("event_types", "client_incident_activated"),))["events"]
        captures = client.history_captures()["captures"]
        for summary in summaries:
            sequence = summary["sequence"]
            event = client.history_detail(sequence)["event"]
            if event["payload"]["incident_id"] != _INCIDENT_ID:
                continue
            # A startup failure can already own the open capture. The
            # published trigger list records the exact incident either way.
            for capture in captures:
                if any(trigger["sequence"] == sequence for trigger in capture["recorded_triggers"]):
                    return capture["capture_id"], sequence
        time.sleep(0.02)
    raise AssertionError(f"incident did not reach a failure capture: {summaries!r}, {captures!r}")


def _history_cli(*arguments: str) -> str:
    result = subprocess.run(
        [sys.executable, "-m", "manyforge_headless_api", "history", *arguments],
        check=False, capture_output=True, text=True, timeout=30,
    )
    assert result.returncode == 0, (arguments, result.returncode, result.stdout, result.stderr)
    return result.stdout


def _check_export(path: Path) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    first, *rows = [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()]
    header = first["history_export"]
    assert header["schema_version"] == "manyforge.history_export.v1"
    assert header["source"] == "http"
    assert header["stopped_at"] is None
    assert header["rows"] == len(rows) > 0
    sequences = [row["sequence"] for row in rows]
    assert sequences == sorted(set(sequences)), sequences

    check = _verify_export_rows(rows)
    assert check == header["chain"]
    assert check["unchained_rows"] == 0
    assert check["own_hash_mismatch_count"] == 0
    assert check["link_mismatch_count"] == 0
    return header, rows


def _verify_export_rows(rows: list[dict[str, Any]]) -> dict[str, Any]:
    check = ChainCheck()
    for row in reversed(rows):
        check.observe(row)
    return check.report()


def test_history_http_exports_verify_against_the_stopped_manager_store(tmp_path: Path) -> None:
    # POSIX sockets need a short path. The exported artifacts can use tmp_path.
    with TemporaryDirectory(prefix="mf-history-") as root:
        with _stack(Path(root)) as stack:
            manager = stack.manager
            assert manager is not None
            with (
                _reported_incident(stack.base_url),
                HeadlessHttpClient(stack.base_url, timeout_seconds=2.0) as client,
            ):
                capture_id, incident_sequence = _capture_with_incident(client)

            change_path = tmp_path / "change-log.ndjson"
            _history_cli(
                "export", "--headless-api-url", stack.base_url, "--retention-class", "change_log",
                "--application-start-id", stack.application_start_id, "--out", str(change_path),
            )
            change_header, changes = _check_export(change_path)
            assert change_header["selection"] == {
                "retention_class": "change_log", "application_start_id": stack.application_start_id,
            }
            assert all(row["application_start_id"] == stack.application_start_id for row in changes)
            assert "application_started" in {row["event"]["event_type"] for row in changes}
            assert incident_sequence not in {row["sequence"] for row in changes}

            capture_path = tmp_path / "incident.ndjson"
            _history_cli(
                "export", "--headless-api-url", stack.base_url, "--capture-id", capture_id,
                "--out", str(capture_path),
            )
            capture_header, incident_rows = _check_export(capture_path)
            assert capture_header["selection"] == {"capture_id": int(capture_id)}
            assert "apply_in_force" in capture_header
            (incident,) = [row for row in incident_rows if row["sequence"] == incident_sequence]
            assert incident["event"]["payload"]["incident_id"] == _INCIDENT_ID

            # Change an exported persistence digest and verify the altered
            # NDJSON rows. The live store and its original export stay intact.
            changed = [
                {**row, "persistence_digest": "sha256:" + "0" * 64}
                if row["sequence"] == incident_sequence else row
                for row in incident_rows
            ]
            damaged_path = tmp_path / "damaged-incident.ndjson"
            damaged_path.write_text(
                "".join(json.dumps(row) + "\n" for row in ({"history_export": capture_header}, *changed)),
                encoding="utf-8",
            )
            _, *damaged = [json.loads(line) for line in damaged_path.read_text(encoding="utf-8").splitlines()]
            result = _verify_export_rows(damaged)
            assert result["own_hash_mismatch_count"] == 1
            assert result["own_hash_mismatches"] == [incident_sequence]
            assert result["link_mismatch_count"] == 0

        assert manager.returncode == 0
        (history,) = stack.history_directory.glob("history.v*.sqlite3")
        report = json.loads(_history_cli("verify", "--history-file", str(history)))
        assert report["schema_version"] == "manyforge.history_verify.v1"
        assert report["holes"]["unexplained_rows"] == 0
        chain = report["chain"]
        exported = {row["sequence"] for row in changes + incident_rows}
        assert chain["oldest_sequence"] <= min(exported) <= max(exported) <= chain["newest_sequence"]
        assert chain["rows"] >= len(exported)
        assert chain["unchained_rows"] == chain["own_hash_mismatch_count"] == chain["link_mismatch_count"] == 0
