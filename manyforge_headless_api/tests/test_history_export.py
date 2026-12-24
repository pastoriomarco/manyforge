"""``history export``: HTTP paging and read-only History file reads, oldest first."""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import sqlite3
from typing import Any

import pytest

from manyforge_headless_api import client as client_module
from manyforge_headless_api import history_export

STORE = Path(__file__).resolve().parents[2] / "manyforge_headless/src/sqlite_event_history_store.cpp"
START = "1" * 16
OTHER = "2" * 16


def store_schema() -> str:
    """The store's own table statements (format 11), read from its source."""
    source = STORE.read_text(encoding="utf-8")
    parts = [re.search(r"constexpr std::string_view " + name + r' = R"sql\((.*?)\)sql";', source, re.S)[1]
             for name in ("kSchema", "kQueryIndexSchema", "kCaptureSchema", "kSummarySchema")]
    return "\n".join(parts)


def history_file(folder: Path, rows: list[tuple[str, int, int | None]]) -> Path:
    """rows: (application start id, program run id or None, UTC ns); closed cleanly.
    Each row carries its payload digest, event digest and chain link as the store writes them."""
    path = folder / "history.v11.sqlite3"
    database = sqlite3.connect(path)
    database.execute("PRAGMA journal_mode=WAL")
    database.executescript(store_schema())
    previous = history_export.CHAIN_START
    for index, (start, run, utc) in enumerate(rows, 1):
        payload = {"message": f"event {index}", **({"program_run_id": run} if run else {})}
        payload_json = json.dumps(payload, sort_keys=True, separators=(",", ":"))
        event_id = f"event-{index:032x}"
        event_digest = history_export.persistence_digest(
            "manyforge.test", event_id, "test_event", 1000 + index, utc, payload_json, "INFO")
        digest = history_export.chain_digest(previous, index, start, event_digest)
        database.execute(
            "INSERT INTO historian_events(sequence,event_id,component,event_type,severity,occurred_at_ns,"
            "payload_json,payload_digest,event_digest,application_start_id,"
            "chain_previous,chain_digest,occurred_at_utc_ns,clock_owner,condition_severity) "
            "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            (index, event_id, "manyforge.test", "test_event", "INFO", 1000 + index, payload_json,
             "sha256:" + hashlib.sha256(payload_json.encode()).hexdigest(), event_digest, start,
             previous, digest, utc, "headless:" + start, "WARN" if index == 2 else "INFO"))
        previous = digest
        if run:
            database.execute("INSERT INTO historian_event_keys VALUES(?,?,?,?)",
                             (index, "program_run_id", str(run), start))
    database.commit()
    database.close()
    return path


def _export(path: Path, **selection: Any) -> list[dict]:
    with (path.parent / "out.ndjson").open("wb") as output:
        history_export.write_oldest_first(
            history_export.file_rows_newest_first(path, **selection), output, max_rows=100)
    lines = (path.parent / "out.ndjson").read_text().splitlines()
    (path.parent / "out.ndjson").unlink()
    return [json.loads(line) for line in lines]


def _verify(path: Path, capsys: pytest.CaptureFixture[str]) -> tuple[int, dict]:
    code = history_export.run_verify(argparse.Namespace(history_file=path, headless_api_url="unused"))
    return code, json.loads(capsys.readouterr().out)


def test_file_mode_reads_one_start_oldest_first_without_writing_beside_the_file(tmp_path: Path) -> None:
    folder = tmp_path / "history"
    folder.mkdir()
    path = history_file(folder, [(START, 1, 10), (START, 1, 20), (OTHER, 1, 30), (START, 2, 40)])
    before = sorted(entry.name for entry in folder.iterdir())
    rows = _export(path, application_start_id=START)
    assert sorted(entry.name for entry in folder.iterdir()) == before == ["history.v11.sqlite3"]
    assert [row["sequence"] for row in rows] == [1, 2, 4]
    assert rows[1] == {
        "sequence": 2,
        "application_start_id": START,
        "event": {"component": "manyforge.test", "event_id": f"event-{2:032x}", "event_type": "test_event",
                  "occurred_at_ns": "1002", "occurred_at_wall": "1970-01-01T00:00:00.000000020Z",
                  "payload": {"message": "event 2", "program_run_id": 1}, "severity": "INFO"},
        "clock_owner": "headless:" + START,
        "occurred_at_utc_ns": "20",
        "wall_clock_regressed": False,
        "condition_severity": "WARN",
        "persistence_digest": rows[1]["persistence_digest"],
        "chain_previous": rows[0]["chain_digest"],
        "chain_digest": rows[1]["chain_digest"],
    }
    assert rows[1]["chain_digest"] == history_export.chain_digest(
        rows[0]["chain_digest"], 2, START, rows[1]["persistence_digest"])


def test_file_mode_filters_program_run_and_utc_window(tmp_path: Path) -> None:
    path = history_file(tmp_path, [(START, 1, 10), (START, 1, 20), (OTHER, 1, 25), (START, 2, 30), (START, 1, 40)])
    assert [row["sequence"] for row in _export(path, application_start_id=START, program_run_id=1)] == [1, 2, 5]
    assert [row["sequence"] for row in _export(
        path, application_start_id=START, program_run_id=1, since_utc_ns=15, until_utc_ns=40)] == [2, 5]


def test_file_mode_reads_more_rows_than_one_batch(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(history_export, "_FILE_BATCH_ROWS", 2)
    path = history_file(tmp_path, [(START, None, index) for index in range(7)])
    assert [row["sequence"] for row in _export(path, application_start_id=START)] == list(range(1, 8))


def test_file_mode_reads_a_live_log_through_its_index(tmp_path: Path) -> None:
    path = history_file(tmp_path, [(START, None, 1)])
    writer = sqlite3.connect(path)
    writer.execute("PRAGMA wal_autocheckpoint=0")
    writer.execute("UPDATE historian_events SET occurred_at_utc_ns=1795515330123456789")
    writer.commit()
    try:
        assert {entry.name for entry in tmp_path.iterdir()} >= {"history.v11.sqlite3-wal", "history.v11.sqlite3-shm"}
        row = _export(path, application_start_id=START)[0]
        # The row's UTC nanoseconds, exact; the member keeps its published name.
        assert row["occurred_at_utc_ns"] == "1795515330123456789"
        assert row["event"]["occurred_at_wall"] == "2026-11-24T10:15:30.123456789Z"
    finally:
        writer.close()


def test_max_rows_keeps_the_newest_rows(tmp_path: Path) -> None:
    rows = iter([{"sequence": sequence} for sequence in (5, 4, 3, 2, 1)])
    with (tmp_path / "out").open("wb") as output:
        result = history_export.write_oldest_first(rows, output, max_rows=3)
    assert result == history_export.ExportResult(3, len((tmp_path / "out").read_bytes()), "max_rows")
    assert [json.loads(line)["sequence"] for line in (tmp_path / "out").read_text().splitlines()] == [3, 4, 5]


def test_max_bytes_stops_before_the_row_that_does_not_fit(tmp_path: Path) -> None:
    line = len(b'{"sequence":5}\n')
    with (tmp_path / "out").open("wb") as output:
        result = history_export.write_oldest_first(
            iter([{"sequence": sequence} for sequence in (5, 4, 3)]), output, max_rows=10, max_bytes=2 * line + 1)
    assert result == history_export.ExportResult(2, 2 * line, "max_bytes")


class _Client:
    pages: list[dict[str, Any]] = []
    calls: list[list[tuple[str, Any]]] = []

    def __init__(self, url: str, *, timeout_seconds: float) -> None:
        self.url = url

    def __enter__(self) -> "_Client":
        return self

    def __exit__(self, *_exc: object) -> None:
        return None

    def request(self, method: str, path: str, *, params: list[tuple[str, Any]]) -> dict[str, Any]:
        assert (method, path) == ("GET", "/api/execution/history/export")
        self.calls.append(params)
        return self.pages[len(self.calls) - 1]


def _parse(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    commands = parser.add_subparsers(dest="command")
    history = commands.add_parser("history")
    history.add_argument("--url", default="http://127.0.0.1:9010")
    history_export.add_parser(history.add_subparsers(dest="history_command"))
    return parser.parse_args(argv)


def test_http_mode_pages_with_before_sequence_and_writes_oldest_first(
        tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]) -> None:
    monkeypatch.setattr(client_module, "HeadlessHttpClient", _Client)
    _Client.calls = []
    _Client.pages = [
        {"events": [{"sequence": 9}, {"sequence": 7}], "truncated": True, "next_before_sequence": 7},
        {"events": [{"sequence": 3}], "truncated": False, "next_before_sequence": None},
    ]
    out = tmp_path / "rows.ndjson"
    args = _parse(["history", "export", "--application-start-id", START, "--program-run-id", "4",
                   "--since", "1970-01-01T00:00:01Z", "--out", str(out)])
    assert history_export.run(args) == 0
    assert _Client.calls == [
        [("application_start_id", START), ("program_run_id", "4"), ("start_utc_ns", 1_000_000_000)],
        [("application_start_id", START), ("program_run_id", "4"), ("start_utc_ns", 1_000_000_000),
         ("before_sequence", 7)],
    ]
    header, *lines = [json.loads(line) for line in out.read_text().splitlines()]
    assert lines == [{"sequence": sequence} for sequence in (3, 7, 9)]
    assert header["history_export"]["rows"] == 3 and header["history_export"]["source"] == "http"
    assert header["history_export"]["chain"]["unchained_rows"] == 3
    assert "Wrote 3 History rows" in capsys.readouterr().err


def test_http_mode_reports_max_rows(tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
                                    capsys: pytest.CaptureFixture[str]) -> None:
    monkeypatch.setattr(client_module, "HeadlessHttpClient", _Client)
    _Client.calls = []
    _Client.pages = [{"events": [{"sequence": 9}, {"sequence": 7}], "truncated": True, "next_before_sequence": 7}]
    out = tmp_path / "rows.ndjson"
    assert history_export.run(_parse(["history", "export", "--program-run-id", "4", "--max-rows", "1",
                                       "--out", str(out)])) == 0
    header, *lines = [json.loads(line) for line in out.read_text().splitlines()]
    assert lines == [{"sequence": 9}] and header["history_export"]["stopped_at"] == "max_rows"
    assert "History export stopped at the row limit. " in capsys.readouterr().err


def test_file_mode_through_run_and_its_refusals(tmp_path: Path) -> None:
    path = history_file(tmp_path, [(START, 1, 10), (OTHER, 1, 20)])
    out = tmp_path / "rows.ndjson"
    assert history_export.run(_parse(["history", "export", "--history-file", str(path), "--program-run-id", "1",
                                      "--out", str(out)])) == 64
    assert history_export.run(_parse(["history", "export", "--history-file", str(path),
                                      "--out", str(out)])) == 64
    assert history_export.run(_parse(["history", "export", "--history-file", str(path),
                                      "--application-start-id", START, "--out", str(out)])) == 0
    assert [json.loads(line).get("sequence") for line in out.read_text().splitlines()[1:]] == [1]
    # The output is never overwritten.
    assert history_export.run(_parse(["history", "export", "--history-file", str(path),
                                      "--application-start-id", START, "--out", str(out)])) == 73
    missing = tmp_path / "missing.ndjson"
    assert history_export.run(_parse(["history", "export", "--history-file", str(tmp_path / "absent.sqlite3"),
                                      "--application-start-id", START, "--out", str(missing)])) == 66
    assert not missing.exists()
    with pytest.raises(SystemExit):
        _parse(["history", "export", "--application-start-id", "0" * 16, "--out", str(out)])
    with pytest.raises(SystemExit):
        _parse(["history", "export", "--application-start-id", START, "--since", "2026-11-24T14:10:00",
                "--out", str(out)])


def test_file_mode_publishes_payload_times_as_wall_text_and_unknown_for_no_time(tmp_path: Path) -> None:
    path = history_file(tmp_path, [("a" * 16, 0, None)])
    database = sqlite3.connect(path)
    database.execute(
        "UPDATE historian_events SET event_type='program_node_counts',payload_json=?",
        (json.dumps({"window": {"from_utc_ns": "1700000000000000001", "to_ns": "5"}}),))
    database.commit()
    database.close()
    [row] = _export(path, application_start_id="a" * 16)
    assert row["event"]["occurred_at_wall"] == "unknown"
    assert row["event"]["payload"] == {
        "window": {"from_wall": "2023-11-14T22:13:20.000000001Z", "to_ns": "5"}}


def test_export_header_reports_the_chain_and_the_pruning_status(tmp_path: Path) -> None:
    path = history_file(tmp_path, [(START, None, 10), (START, None, 20), (START, None, 30)])
    out = tmp_path / "rows.ndjson"
    assert history_export.run(_parse(["history", "export", "--history-file", str(path),
                                      "--application-start-id", START, "--out", str(out)])) == 0
    header, *rows = [json.loads(line) for line in out.read_text().splitlines()]
    body = header["history_export"]
    assert body["schema_version"] == history_export.HEADER_SCHEMA and body["rows"] == 3 == len(rows)
    assert body["chain"]["own_hash_mismatch_count"] == 0 and body["chain"]["link_mismatch_count"] == 0
    assert body["chain"]["unlinked_neighbours"] == 0
    assert body["retention"]["partitions"][3] == {
        "partition": "change_log", "pruned_count": "0", "pruned_bytes": "0", "last_pruned_sequence": None}


def test_export_selects_a_retention_class_across_starts(tmp_path: Path) -> None:
    path = history_file(tmp_path, [(START, None, 10), (OTHER, None, 20), (START, None, 30)])
    database = sqlite3.connect(path)
    database.execute("UPDATE historian_events SET retention_class=3 WHERE sequence IN (1,3)")
    database.commit()
    database.close()
    rows = [row for row in _export(path, retention_class="change_log") if "sequence" in row]
    assert [row["sequence"] for row in rows] == [1, 3]
    # Sequence 2 is left out by the selection: the neighbours are counted unlinked, not mismatched.
    check = history_export.ChainCheck()
    for row in reversed(rows):
        check.observe(row)
    assert check.link_mismatch_count == 0 and check.unlinked_neighbours == 1


def test_verify_finds_a_modified_row_a_deleted_row_and_unaccounted_holes(
        tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    path = history_file(tmp_path, [(START, None, index) for index in range(1, 6)])
    code, report = _verify(path, capsys)
    assert code == 0 and report["holes"] == {"gaps": 0, "missing_rows": 0, "pruned_rows": 0, "unexplained_rows": 0}
    database = sqlite3.connect(path)
    # A modified payload (its stored digest no longer matches) ...
    database.execute("UPDATE historian_events SET payload_json='{\"message\":\"x\"}' WHERE sequence=2")
    # ... a modified chain digest ...
    database.execute("UPDATE historian_events SET chain_digest='sha256:' || hex(zeroblob(32)) "
                     "WHERE sequence=4")
    # ... and a deleted middle row, which pruning did not account for.
    database.execute("DELETE FROM historian_events WHERE sequence=3")
    database.commit()
    database.close()
    code, report = _verify(path, capsys)
    assert code == 1
    assert report["chain"]["own_hash_mismatches"] == [4, 2]
    assert report["holes"]["unexplained_rows"] == 1 and report["holes"]["gaps"] == 1


def test_verify_accounts_for_pruned_holes(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    path = history_file(tmp_path, [(START, None, index) for index in range(1, 6)])
    database = sqlite3.connect(path)
    database.execute("DELETE FROM historian_events WHERE sequence IN (1,3)")
    database.execute("UPDATE historian_retention SET pruned_count=2,pruned_bytes=10,last_pruned_sequence=3 "
                     "WHERE partition=0")
    database.commit()
    database.close()
    code, report = _verify(path, capsys)
    assert code == 0
    assert report["holes"] == {"gaps": 1, "missing_rows": 2, "pruned_rows": 2, "unexplained_rows": 0}
    assert report["chain"]["link_mismatch_count"] == 0 and report["chain"]["unlinked_neighbours"] == 1


def test_adjacent_rows_with_a_broken_link_are_reported() -> None:
    check = history_export.ChainCheck()
    first = {"sequence": 1, "application_start_id": START, "persistence_digest": "sha256:" + "a" * 64,
             "chain_previous": history_export.CHAIN_START}
    first["chain_digest"] = history_export.chain_digest(
        first["chain_previous"], 1, START, first["persistence_digest"])
    second = {"sequence": 2, "application_start_id": START, "persistence_digest": "sha256:" + "b" * 64,
              "chain_previous": "sha256:" + "c" * 64}
    second["chain_digest"] = history_export.chain_digest(
        second["chain_previous"], 2, START, second["persistence_digest"])
    check.observe(second)
    check.observe(first)
    assert check.own_mismatch_count == 0 and check.link_mismatches == [2]


def test_incident_header_names_the_apply_in_force(tmp_path: Path) -> None:
    path = history_file(tmp_path, [(START, None, 1), (START, None, 2), (START, None, 3)])
    database = sqlite3.connect(path)
    apply = {"apply_id": 7, "outcome": "succeeded",
             "after": {"content": [{"content_digest": "sha256:" + "d" * 64, "role": "program"}]}}
    database.execute("UPDATE historian_events SET event_type='apply_finished', payload_json=? WHERE sequence=1",
                     (json.dumps(apply),))
    database.execute("INSERT INTO historian_event_keys VALUES(3,'signal_recording_id',?,?)",
                     ("0123456789abcdef-1", START))
    database.commit()
    database.close()
    out = tmp_path / "incident.ndjson"
    assert history_export.run(_parse(["history", "export", "--history-file", str(path), "--signal-recording-id",
                                      "0123456789abcdef-1", "--out", str(out)])) == 0
    header, *rows = [json.loads(line) for line in out.read_text().splitlines()]
    assert [row["sequence"] for row in rows] == [3]
    assert header["history_export"]["apply_in_force"] == {
        "sequence": 1, "event_id": f"event-{1:032x}", "apply_id": 7, "outcome": "succeeded",
        "content": [{"content_digest": "sha256:" + "d" * 64, "role": "program"}]}


def test_the_export_record_names_the_filters_and_the_caller() -> None:
    from manyforge_headless_api import activity_history

    token = activity_history.bind_request_caller("req-1", "mcp", "10.0.0.7")
    try:
        record = activity_history.history_export_record({
            "retention_class": "change_log", "search": "", "components": ["a", "b"], "event_types": [],
            "end_ns": 9_007_199_254_740_993, "capture_id": 4, "application_start_id": None,
            "limit": 32, "before_sequence": 5})
    finally:
        activity_history.unbind_request_caller(token)
    # OD-598 (5): one typed member per filter set (times as decimal text);
    # paging, unset and empty fields are left out.
    assert record == {
        "filters": {"retention_class": "change_log", "components": ["a", "b"],
                    "end_ns": "9007199254740993", "capture_id": 4},
        "caller": {"request_id": "req-1", "transport": "mcp", "client_address": "10.0.0.7",
                   "assurance": "unverified"}}
