"""The History queue load gate (scripts/soak/history_load): its generated
Programs and one pass of its driver over a fake workbench.

The fake answers the Composer routes the driver uses (load_soak's New, Load,
Execute, Start and Reset; History health, pages and details) with the live
shapes in a coarse model: while the run is running, every health read
produces and stores a batch of records. It only shows that the driver counts
both sides, samples and judges; it does not stand for the product's History.
"""

from __future__ import annotations

import importlib.util
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import sys
import threading
from typing import Any
from urllib.parse import parse_qs, urlparse

import pytest

REPOSITORY = Path(__file__).resolve().parents[1]


def _load(name: str, path: str) -> Any:
    spec = importlib.util.spec_from_file_location(name, REPOSITORY / path)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


hl = _load("history_load", "scripts/soak/history_load/history_load.py")
bs = _load("history_build_scenarios", "scripts/soak/history_load/build_scenarios.py")

START = "0123456789abcdef"
BATCH = 7


# ---------------------------------------------------------------- the Programs

def _kinds(forest: list[dict[str, Any]]) -> dict[str, str]:
    out: dict[str, str] = {}
    pending = list(forest)
    while pending:
        node = pending.pop()
        out[node["instance_id"]] = node["node_id"]
        pending.extend(node["children"])
    return out


def test_programs_use_catalog_nodes_on_the_example_bank(tmp_path: Path) -> None:
    catalog = (REPOSITORY / "manyforge_behavior/resources/node_catalog.yaml").read_text()
    forests = bs.forests()
    assert set(forests) == set(bs.SCENARIOS) == {f"{name}" for name in hl.PHASES.values()}
    for forest in forests.values():
        for kind in _kinds(forest).values():
            assert f"\n- id: {kind}\n" in catalog, kind
    assert sorted(_kinds(forests["history_io_write_loop"]).values()) == [
        "io.set_output", "io.set_output", "repeat", "sequence"]
    deployment = json.loads((REPOSITORY / "examples/mock_lite6_io_nodes.scenario/deployment.yaml").read_text())
    signals = {(s["controllable_component_id"], s["signal_name"]): s["direction"]
               for c in deployment["components"] if c["component_id"] == "station_io"
               for s in c["configuration"]["runtime_configuration"]["io_signals"]}
    assert signals[(bs.CLAMP["component_id"], bs.CLAMP["signal_name"])] == "output"
    assert signals[(bs.PART["component_id"], bs.PART["signal_name"])] == "input"
    keys = {k["key"] for k in bs.blackboard()["keys"]}
    assert keys == {"hist.part_initial"}


def _project_paths(value: Any) -> list[str]:
    if isinstance(value, dict):
        return [p for k, v in value.items() for p in ([v] if k == "project_path" else _project_paths(v))]
    if isinstance(value, list):
        return [p for v in value for p in _project_paths(v)]
    return []


def _without_project_paths(value: Any) -> Any:
    if isinstance(value, dict):
        return {k: _without_project_paths(v) for k, v in value.items() if k != "project_path"}
    if isinstance(value, list):
        return [_without_project_paths(v) for v in value]
    return value


def test_generate_writes_both_scenarios(tmp_path: Path) -> None:
    tree = tmp_path / "tree"
    (tree / "examples").mkdir(parents=True)
    (tree / "VERSION").write_text("0.5.0\n")
    source = REPOSITORY / "examples/mock_lite6_io_nodes.scenario"
    (tree / "examples/mock_lite6_io_nodes.scenario").mkdir()
    for member in ("deployment.yaml", "program.yaml", "scenario.yaml"):
        (tree / "examples/mock_lite6_io_nodes.scenario" / member).write_bytes((source / member).read_bytes())

    class Canonical:
        raw_sha256_digest = staticmethod(lambda raw: "sha256:" + str(len(raw)))
        canonical_json_bytes = staticmethod(lambda value: json.dumps(value, sort_keys=True).encode())

    folders = bs.generate(tree, Canonical)
    assert [f.name for f in folders] == ["history_io_write_loop.scenario", "history_wait_loop.scenario"]
    for folder in folders:
        manifest = json.loads((folder / "scenario.yaml").read_text())
        assert manifest["scenario_id"] == folder.name.removesuffix(".scenario")
        assert manifest["saved_status"]["manyforge_version"] == "0.5.0"
        # The Deployment is the example's, its model paths rebased to the new folder.
        written, original = (json.loads((d / "deployment.yaml").read_text()) for d in (folder, source))
        moved, kept = _project_paths(written), _project_paths(original)
        assert moved and len(moved) == len(kept)
        for new, old in zip(moved, kept):
            assert ((folder / new).resolve().relative_to(tree.resolve())
                    == (source / old).resolve().relative_to(REPOSITORY.resolve()))
            assert (REPOSITORY / folder.relative_to(tree) / new).resolve().exists()
        assert _without_project_paths(written) == _without_project_paths(original)
        program = json.loads((folder / "program.yaml").read_text())
        assert program["forest"] == bs.forests()[manifest["scenario_id"]]


# ---------------------------------------------------------------- the fake cell

class FakeCell:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.run_id: int | None = None
        self.run_state = "running"
        self.runs = 0
        self.ended: list[dict[str, Any]] = []
        self.apply_ended: list[dict[str, Any]] = []
        self.counts = {k: 0 for k in hl.COUNTERS}
        self.sequence = 100
        self.special: list[dict[str, Any]] = []
        self.work: list[dict[str, Any]] = []
        self.evidence = "valid"
        self.wait_loop = False
        self.overflow_per_read = 0
        self.halt_after_reads: int | None = None
        self.reads = 0
        self.posts: list[str] = []

    def produce(self) -> None:
        if self.run_id is None or self.run_state != "running":
            return
        self.reads += 1
        self.counts["accepted_count"] += BATCH
        self.counts["delivered_count"] += BATCH
        self.counts["overflow_count"] += self.overflow_per_read
        self.sequence += BATCH
        run = self.run_id + int(self.evidence == "other_run")
        if self.evidence != "unrelated":
            for i in range(1 if self.wait_loop else 2):
                seq = self.sequence - i
                if self.wait_loop:
                    kind = "program_node_counts"
                    node = "wait_part"
                    count = int(self.evidence != "zero")
                    payload = {"program_run_id": run, "application_start_id": START,
                               "nodes": [{"node_instance_id": node, "succeeded": count, "failed": 0}],
                               "totals": {"succeeded": count, "failed": 0}}
                else:
                    kind = "program_node_attempt_finished"
                    node = "clamp_on" if i or self.evidence == "one_side" else "clamp_off"
                    payload = {"subject": "io.set_output", "outcome": "succeeded",
                               "attempt": {"program_run_id": run, "node_instance_id": node,
                                           "node_attempt_id": seq}}
                self.work.append({"sequence": seq, "event_type": kind, "node": node,
                                  "run": run, "payload": payload})
        if self.halt_after_reads is not None and self.reads >= self.halt_after_reads:
            self.run_state = "halted"
            self.sequence += 1
            self.counts["accepted_count"] += 1
            self.counts["delivered_count"] += 1
            self.special.append({"sequence": self.sequence, "event_type": "stop_event_accepted",
                                 "payload": {"journal_payload": {"source_label": "disk_cannot_keep_records",
                                                                 "event_id": 9}}})

    def retention(self) -> dict[str, Any]:
        return {"partitions": [
            {"partition": "routine", "retained_count": str(self.sequence), "pruned_count": "0",
             "retained_bytes": str(self.sequence * 300), "pruned_bytes": "0"},
            {"partition": "change_log", "retained_count": "3", "pruned_count": "0",
             "retained_bytes": "900", "pruned_bytes": "0"}]}

    def cycle(self) -> dict[str, Any]:
        active = self.run_id is not None
        return {"state": "running" if active else "idle_after_reset", "program_run_id": self.run_id,
                "cycle_generation": 1, "cycle_claim_generation": 1, "terminal_or_settlement_reference": None,
                "scene_clear": {"state": "succeeded"},
                "runner_commands": {"in_progress": None, "ended": self.ended[:16]}}

    def get(self, url: str) -> tuple[int, Any]:
        parsed = urlparse(url)
        path, query = parsed.path, parse_qs(parsed.query)
        parts = path.strip("/").split("/")
        if path == "/api/runtime":
            return 200, {"application_start_id": START}
        if path == "/api/cycle/status":
            return 200, self.cycle()
        if path == "/api/deployment/workspace":
            return 200, {"apply_commands": {"in_progress": None, "ended": self.apply_ended[:16]}}
        if path == "/api/scene":
            return 200, {"logical_scene": {"payload": {"snapshot": {"objects": [], "carried_object_attachments": []}}}}
        if path == "/api/source-model":
            return 200, {}
        if path == "/api/components":
            return 200, []
        if path == "/api/program/readiness":
            return 200, {"can_execute": self.run_id is None}
        if path == "/api/program/applied":
            return 200, {"scenario_id": "history_io_write_loop", "source_document_digest": "sha256:" + "1" * 64,
                         "source": {"record_digest": "sha256:" + "2" * 64}}
        if path == "/api/program/workspace":
            return 200, {"draft": {"programRevision": "sha256:" + "3" * 64}}
        if parts[:3] == ["api", "program", "runs"]:
            assert query.get("application_start_id") == [START]
            if len(parts) == 4:
                return 200, {"state": self.run_state if int(parts[3]) == self.run_id else "stopped"}
            return 200, {"execution_selections": {"hold_revision": 1, "groups": [
                {"group_id": "program", "state": "running" if self.started else "ready", "start_allowed": True}]}}
        if path == "/api/execution/history/health":
            self.produce()
            return 200, {"schema_version": "manyforge.async_historian_health.v3", "available": True,
                         "accepting": True, "error": None, "queue_depth": 3 if self.run_id else 0,
                         "queue_capacity": 1218, "write_in_flight": False, **self.counts}
        if path == "/api/execution/history":
            limit = int(query["limit"][0])
            types = query.get("event_types")
            if types and any(t.startswith("program_node_") for t in types):
                before = int(query.get("before_sequence", [self.sequence + 1])[0])
                after = int(query.get("after_sequence", [0])[0])
                selected = [r for r in self.work if after < r["sequence"] < before
                            and r["event_type"] in types
                            and ("node_instance_id" not in query or r["node"] in query["node_instance_id"])]
                ascending = "after_sequence" in query
                selected.sort(key=lambda r: r["sequence"], reverse=not ascending)
                page = selected[:limit]
                cursor = page[-1]["sequence"] if len(selected) > limit else None
                return 200, {"events": [{"sequence": r["sequence"], "application_start_id": START,
                                         "event": {"event_type": r["event_type"], "program_run_id": str(r["run"])}}
                                        for r in page], "truncated": cursor is not None,
                             "next_before_sequence": None if ascending else cursor,
                             "next_after_sequence": cursor if ascending else None}
            if types:
                rows = [r for r in reversed(self.special) if r["event_type"] in types][:limit]
            else:
                rows = [{"sequence": self.sequence - i, "event_type": "io_signal_write"} for i in range(limit)]
            return 200, {"events": [{"sequence": r["sequence"], "application_start_id": START,
                                     "event": {"event_type": r["event_type"]}} for r in rows],
                         "next_before_sequence": None, "retention": self.retention()}
        if parts[:3] == ["api", "execution", "history"] and len(parts) == 4:
            sequence = int(parts[3])
            work = next((r for r in self.work if r["sequence"] == sequence), None)
            if work:
                return 200, {"sequence": sequence, "event": {"event_type": work["event_type"],
                                                             "payload": work["payload"]}}
            special = next((r for r in self.special if r["sequence"] == sequence), None)
            return 200, {"event": {"payload": special["payload"] if special else {"value": "x" * (sequence % 50)}}}
        return 404, {"detail": {"code": "not_found", "path": path}}

    started = False

    def command(self, body: dict[str, Any], kind: str, rows: list[dict[str, Any]]) -> tuple[int, Any]:
        rows.insert(0, {"request_key": body["request_key"], "kind": kind,
                        "end": {"outcome": "succeeded", "error": None}})
        return 200, {"command": {"request_key": body["request_key"], "kind": kind}}

    def post(self, path: str, body: dict[str, Any]) -> tuple[int, Any]:
        self.posts.append(path)
        if path == "/api/scenario/load":
            self.wait_loop = "history_wait_loop" in body["path"]
        if path in ("/api/scenario/new", "/api/scenario/load"):
            return self.command(body, path.rsplit("/", 1)[1], self.apply_ended)
        if path == "/api/program/runs":
            self.runs += 1
            self.run_id, self.run_state, self.started, self.reads = self.runs, "running", False, 0
            return self.command(body, "start", self.ended)
        if path.endswith("/motion-start"):
            self.started = True
            return self.command(body, "start_motion", self.ended)
        if path == "/api/program/cycle/reset":
            self.run_id = None
            return self.command(body, "reset", self.ended)
        return 404, {"detail": {"code": "not_found"}}


@pytest.fixture
def fake() -> Any:
    cell = FakeCell()

    class Handler(BaseHTTPRequestHandler):
        def _answer(self, status: int, body: Any) -> None:
            raw = json.dumps(body).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def do_GET(self) -> None:  # noqa: N802
            with cell.lock:
                self._answer(*cell.get(self.path))

        def do_POST(self) -> None:  # noqa: N802
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            with cell.lock:
                self._answer(*cell.post(self.path, body))

        def log_message(self, *args: Any) -> None:
            pass

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    cell.url = f"http://127.0.0.1:{server.server_address[1]}"
    yield cell
    server.shutdown()


ARGS = ["--minutes", "0.005", "--sample-s", "0.03", "--size-every", "1", "--size-sample", "2",
        "--machine", "fake", "--commit", "abc"]


def _checks(phase: dict[str, Any]) -> dict[str, str]:
    return {c["name"]: c["outcome"] for c in phase["checks"]}


def test_both_phases_pass_on_a_clean_cell(fake: Any, tmp_path: Path) -> None:
    assert hl.main(["--base-url", fake.url, "--out", str(tmp_path), *ARGS]) == 0
    summary = json.loads((tmp_path / "summary.json").read_text())
    assert summary["verdict"] == "PASS" and [p["phase"] for p in summary["phases"]] == ["io_write", "wait"]
    for phase in summary["phases"]:
        assert set(_checks(phase).values()) == {"PASS"}, phase["checks"]
        assert phase["stored"] == phase["produced"] > 0
        assert phase["stored_by_partition"]["routine"]["bytes_per_record"] == 300.0
        assert phase["stored_by_partition"]["change_log"]["records"] == 0
        assert phase["metrics"]["queue_high_water_sampled"] == 3
        assert phase["metrics"]["payload_json_bytes_sampled"]["io_signal_write"]["n"] > 0
        assert "not observable" in phase["metrics"]["commit_latency"]
        assert phase["scenario_path"].startswith(hl.DEFAULT_SCENARIO_ROOT)
    assert fake.posts.count("/api/scenario/load") == 2 and fake.posts.count("/api/program/cycle/reset") == 2
    rows = (tmp_path / "samples-io_write.jsonl").read_text().splitlines()
    assert rows and all(json.loads(r)["run_state"] == "running" for r in rows)
    text = (tmp_path / "summary.txt").read_text()
    assert text.startswith("History queue load gate: PASS") and "latency_motion" in text


def test_an_overflow_fails_the_overflow_and_count_checks(fake: Any, tmp_path: Path) -> None:
    fake.overflow_per_read = 2
    assert hl.main(["--base-url", fake.url, "--out", str(tmp_path), "--phases", "io_write", *ARGS]) == 1
    phase = json.loads((tmp_path / "summary.json").read_text())["phases"][0]
    checks = _checks(phase)
    assert checks["no_queue_overflow"] == "FAIL" and checks["history_count_equals_produced"] == "FAIL"
    assert checks["no_od215_halt"] == "PASS" and checks["run_kept_running"] == "PASS"
    assert phase["produced"] - phase["stored"] == phase["counter_deltas"]["overflow_count"] > 0


def test_a_disk_halt_ends_the_phase_and_fails(fake: Any, tmp_path: Path) -> None:
    fake.halt_after_reads = 15
    assert hl.main(["--base-url", fake.url, "--out", str(tmp_path), "--phases", "wait",
                    *ARGS[:1], "1", *ARGS[2:]]) == 1
    phase = json.loads((tmp_path / "summary.json").read_text())["phases"][0]
    checks = _checks(phase)
    assert checks["run_kept_running"] == "FAIL" and checks["no_od215_halt"] == "FAIL"
    assert phase["ended_early"]["state"] == "halted"
    assert {"sequence": fake.special[0]["sequence"], "event_id": 9} in phase["od215_halts"]
    assert checks["history_count_equals_produced"] == "PASS"


def test_diagnostic_label_and_burst_metrics(fake: Any, tmp_path: Path) -> None:
    assert hl.main(["--base-url", fake.url, "--out", str(tmp_path), "--phases", "io_write", *ARGS]) == 0
    summary = json.loads((tmp_path / "summary.json").read_text())
    assert summary["kind"] == "diagnostic"
    assert "DIAGNOSTIC" in (tmp_path / "summary.txt").read_text().splitlines()[0]
    burst = summary["phases"][0]["metrics"]["burst"]
    assert burst["first_interval"] and burst["first_second"] and burst["max_arrivals_per_s"] > 0
    assert burst["first_overflow_between_s"] is None
    assert _checks(summary["phases"][0])["workload_progressed"] == "PASS"


def test_overflow_is_bracketed_between_samples(fake: Any, tmp_path: Path) -> None:
    fake.overflow_per_read = 1
    hl.main(["--base-url", fake.url, "--out", str(tmp_path), "--phases", "io_write", *ARGS])
    low, high = json.loads((tmp_path / "summary.json").read_text())["phases"][0]["metrics"]["burst"][
        "first_overflow_between_s"]
    assert 0 <= low <= high


@pytest.mark.parametrize("evidence", ["other_run", "zero", "unrelated"])
def test_short_wait_without_its_own_success_is_unjudged(fake: Any, tmp_path: Path, evidence: str) -> None:
    fake.evidence = evidence
    assert hl.main(["--base-url", fake.url, "--out", str(tmp_path), "--phases", "wait", *ARGS]) == 1
    phase = json.loads((tmp_path / "summary.json").read_text())["phases"][0]
    assert _checks(phase)["workload_progressed"] == "UNJUDGED" and phase["produced"] > 0
    assert phase["verdict"] == "UNJUDGED"


def test_progress_must_continue_in_the_last_quarter() -> None:
    burst = hl.Burst({"accepted_count": 0, "overflow_count": 0})
    for t, n in ((0, 0), (1, 5), (2, 9), (3, 9), (4, 9)):
        burst.add(float(t), {"accepted_count": n, "overflow_count": 0, "delivered_count": n})
    assert not burst.progressed(0.0)
    burst.add(5.0, {"accepted_count": 12, "overflow_count": 0, "delivered_count": 12})
    assert burst.progressed(0.0)


def test_a_failed_controls_read_is_not_an_empty_selection(fake: Any, tmp_path: Path) -> None:
    real = fake.get

    def broken(url: str) -> tuple[int, Any]:
        return (500, {}) if url.endswith("/runtime-controls") or "runtime-controls?" in url else real(url)

    fake.get = broken
    assert hl.main(["--base-url", fake.url, "--out", str(tmp_path), "--phases", "wait",
                    "--action-timeout", "1", *ARGS]) == 1
    phase = json.loads((tmp_path / "summary.json").read_text())["phases"][0]
    assert phase["error"]["step"] == "start" and phase["error"]["info"]["controls_read"] == "failed"


def test_sample_output_is_bounded(tmp_path: Path) -> None:
    output = hl.Output(tmp_path, 100)
    for i in range(10):
        output.write("s.jsonl", {"i": i, "pad": "x" * 20})
    assert (tmp_path / "s.jsonl").stat().st_size <= 100 and output.dropped > 0


def test_arguments() -> None:
    args = hl.parse_args(["--out", "x"])
    assert args.minutes == 30.0 and args.phases == ["io_write", "wait"]
    with pytest.raises(SystemExit):
        hl.parse_args(["--out", "x", "--minutes", "0"])
    with pytest.raises(SystemExit):
        hl.parse_args([])


def test_boundary_samples_do_not_duplicate_writes(monkeypatch: pytest.MonkeyPatch) -> None:
    cell = FakeCell()
    cell.run_id = 1
    monkeypatch.setattr(hl, "read", lambda path: cell.get(path)[1])

    def progress() -> dict:
        return hl.workload_progress("io_write", START, 1, 100, cell.sequence, 30.0)

    cell.produce()
    assert progress()["outcome"] == "FAIL"  # both directions returned the same pair
    cell.evidence = "one_side"
    cell.produce()
    assert progress()["outcome"] == "FAIL"
    cell.evidence = "valid"
    cell.produce()
    assert progress()["outcome"] == "PASS"


def test_wait_requires_positive_counts_in_this_run(monkeypatch: pytest.MonkeyPatch) -> None:
    cell = FakeCell()
    cell.run_id = 1
    cell.wait_loop = True
    monkeypatch.setattr(hl, "read", lambda path: cell.get(path)[1])
    cell.produce()
    for start, run in ((START, 2), ("fedcba9876543210", 1)):
        assert hl.workload_progress("wait", start, run, 100, cell.sequence, 5.0)["outcome"] == "FAIL"
    result = hl.workload_progress("wait", START, 1, 100, cell.sequence, 5.0)
    assert result["outcome"] == "PASS"
    assert result["observed"]["sampled_count_rows"] == 1
