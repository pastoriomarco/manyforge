"""The A2 per-Apply gate analyser (scripts/soak/a2_gate) on synthetic
load_soak output and container logs."""

from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import sys
from typing import Any

REPOSITORY = Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location("a2_gate", REPOSITORY / "scripts/soak/a2_gate/a2_gate.py")
assert _spec and _spec.loader
a2 = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = a2
_spec.loader.exec_module(a2)

T0 = 1_766_300_000_000_000_000  # ns


def _iso(seconds: float) -> str:
    return a2.datetime.fromtimestamp(seconds, a2.timezone.utc).isoformat(timespec="milliseconds")


def _stamp(seconds: float) -> str:
    return a2.datetime.fromtimestamp(seconds, a2.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%f") + "123Z"


def _soak(folder: Path, apply_ms: list[int], outcomes: list[str] | None = None, with_rows: bool = True) -> None:
    folder.mkdir(parents=True)
    rows = []
    for i, ms in enumerate(apply_ms):
        start = T0 / 1e9 + i * 100
        scenario = "mock_dual_arm_workbench" if i % 2 else "mock_dual_arm_shared_group"
        row: dict[str, Any] = {"case": "a", "scenario": scenario,
                               "rep": i // 2, "outcome": (outcomes or ["pass"] * len(apply_ms))[i],
                               "start": _iso(start), "end": _iso(start + 50)}
        if with_rows:
            accepted = int(T0 + i * 100 * 10**9 + 10**9)
            row["apply_rows"] = [
                {"step": "new", "outcome": "succeeded", "accepted_at_ns": str(accepted - 10**9),
                 "finished_at_ns": str(accepted - 5 * 10**8)},
                {"step": "load", "outcome": "succeeded", "accepted_at_ns": str(accepted),
                 "finished_at_ns": str(accepted + ms * 10**6 + 1)}]
        rows.append(row)
    (folder / "attempts.jsonl").write_text("".join(json.dumps(r) + "\n" for r in rows))


def _log(path: Path, lines: list[tuple[float | None, str]]) -> None:
    path.write_text("".join((f"{_stamp(t)} " if t is not None else "") + text + "\n" for t, text in lines))


def test_counts_per_transport_and_judges(tmp_path: Path) -> None:
    base = T0 / 1e9
    _soak(tmp_path / "fast", [1000, 2000, 3000, 4000])
    _log(tmp_path / "fast.log", [
        (base + 2, "[INFO] [ros2_control_node-1]: process started with pid [101]"),
        (base + 2, "[INFO] [robot_state_publisher-2]: process started with pid [102]"),
        (base + 3, "[WARN] [1766300003.1] [controller_manager]: Waiting for data on 'robot_description' topic "
                   "to finish initialization"),
        (base + 4, "[INFO] [robot_state_publisher-2]: process has finished cleanly [pid 102]"),
        (base + 5, "[INFO] [spawner-3]: process started with pid [103]"),
        (base + 102, "[INFO] [ros2_control_node-1]: process started with pid [201]"),
        (base + 103, "[WARN] [rmw]: failed to send response to /manyforge/a/controller_manager/switch_controller "
                     "(timeout): client will not receive response"),
        # A forwarded copy of the same line: counted once.
        (base + 103.5, "[WARN] [rmw]: failed to send response to /manyforge/a/controller_manager/switch_controller "
                       "(timeout): client will not receive response"),
        (base + 1000, "error code component_launch_not_settled"),
        (None, "controller_load_timeout seen"),
    ])
    _soak(tmp_path / "cyclone", [500, 600, 700, 800])
    _log(tmp_path / "cyclone.log", [(base + 2, "[INFO] [ros2_control_node-1]: process started with pid [7]")])

    out = tmp_path / "report"
    code = a2.main(["--out", str(out), "--min-loads", "2", "--max-apply-p95-ms", "3500",
                    "--max-process-starts-per-load", "2",
                    "--run", "rmw_fastrtps_cpp", str(tmp_path / "fast"), str(tmp_path / "fast.log"),
                    "--run", "rmw_cyclonedds_cpp", str(tmp_path / "cyclone"), str(tmp_path / "cyclone.log")])
    assert code == 1
    results = {r["transport"]: r for r in json.loads((out / "a2_summary.json").read_text())["results"]}
    fast, cyclone = results["rmw_fastrtps_cpp"], results["rmw_cyclonedds_cpp"]
    assert fast["apply_ms"]["n"] == 4 and fast["apply_ms"]["p50"] == 2000.0 and fast["apply_ms"]["max"] == 4000.0
    assert fast["apply_ms"]["p95"] == 4000.0
    assert fast["log_totals"]["lost_replies"] == 1 and fast["log_totals"]["robot_description_waits"] == 1
    assert fast["log_totals"]["launch_not_settled"] == 1 and fast["log_hits_outside_attempts"] == 2
    assert fast["log_totals"]["controller_load_timeout"] == 1
    assert fast["affected_loads"] == {"lost_replies": 1, "robot_description_waits": 1, "launch_not_settled": 0}
    first = fast["per_attempt"][0]
    assert first["process_starts"] == {"ros2_control_node": 1, "robot_state_publisher": 1, "spawner": 1}
    assert first["peak_new_processes"] == 2
    assert fast["process_starts_per_load"]["max"] == 3
    checks = {c["name"]: c["outcome"] for c in fast["checks"]}
    assert checks["lost_replies"] == checks["robot_description_waits"] == checks["launch_not_settled"] == "FAIL"
    assert checks["apply_p95_ms"] == "FAIL" and checks["process_starts_per_load"] == "FAIL"
    assert checks["apply_max_ms"] == "UNJUDGED" and checks["participant_count"] == "UNJUDGED"
    assert fast["verdict"] == "FAIL"
    # Clean transport: every judged criterion passes; the participant count stays open.
    assert {c["name"]: c["outcome"] for c in cyclone["checks"]}["apply_p95_ms"] == "PASS"
    assert cyclone["verdict"] == "OPEN"
    text = (out / "a2_summary.txt").read_text()
    assert "rmw_fastrtps_cpp" in text and "FAIL" in text and "OPEN" in text


def test_campaign_without_apply_rows_and_failed_attempts(tmp_path: Path) -> None:
    _soak(tmp_path / "zenoh", [1, 1, 1], outcomes=["pass", "fail", "pass"], with_rows=False)
    (tmp_path / "zenoh.log").write_text("")
    out = tmp_path / "report"
    assert a2.main(["--out", str(out), "--run", "rmw_zenoh_cpp", str(tmp_path / "zenoh"),
                    str(tmp_path / "zenoh.log")]) == 1
    result = json.loads((out / "a2_summary.json").read_text())["results"][0]
    checks = {c["name"]: c["outcome"] for c in result["checks"]}
    assert checks["terminal_outcomes"] == "FAIL" and checks["apply_time_measured"] == "FAIL"
    assert checks["loads_per_scenario"] == "FAIL"  # default 20 per Scenario
    assert result["apply_ms"]["n"] == 0 and result["apply_ms"]["attempts_without_apply_rows"] == 3


def test_time_parsing() -> None:
    assert a2.parse_time("2026-12-21T10:00:00.123456789Z") == a2.parse_time("2026-12-21T10:00:00.123456+00:00")
    assert a2.percentile([1, 2, 3, 4], 0.5) == 2 and a2.percentile([], 0.5) is None


def _run(tmp_path: Path, *extra: str) -> dict[str, Any]:
    out = tmp_path / "report"
    code = a2.main(["--out", str(out), "--min-loads", "1", *extra])
    result = json.loads((out / "a2_summary.json").read_text())["results"][0]
    result["code"] = code
    result["by_name"] = {c["name"]: c["outcome"] for c in result["checks"]}
    return result


def test_missing_or_empty_log_leaves_log_criteria_open(tmp_path: Path) -> None:
    _soak(tmp_path / "s", [1000, 1000])
    for name, make in (("missing", False), ("empty", True)):
        log = tmp_path / f"{name}.log"
        if make:
            log.write_text("")
        r = _run(tmp_path, "--max-process-starts-per-load", "5", "--run", "t", str(tmp_path / "s"), str(log))
        for c in ("lost_replies", "robot_description_waits", "launch_not_settled", "process_starts_per_load"):
            assert r["by_name"][c] == "UNJUDGED", (name, c)
        assert r["verdict"] == "OPEN" and r["code"] == 2


def test_log_without_lines_in_any_attempt_window_is_open(tmp_path: Path) -> None:
    _soak(tmp_path / "s", [1000, 1000])
    _log(tmp_path / "l.log", [(T0 / 1e9 + 10_000, "unrelated"), (None, "no stamp")])
    r = _run(tmp_path, "--run", "t", str(tmp_path / "s"), str(tmp_path / "l.log"))
    assert r["by_name"]["lost_replies"] == "UNJUDGED"
    _log(tmp_path / "l.log", [(T0 / 1e9 + 2, "in window")])
    assert _run(tmp_path, "--run", "t", str(tmp_path / "s"), str(tmp_path / "l.log"))["by_name"]["lost_replies"] == "PASS"


def test_skips_do_not_count_and_every_required_scenario_needs_loads(tmp_path: Path) -> None:
    _soak(tmp_path / "s", [1000, 1000, 1000, 1000], outcomes=["pass", "skip", "pass", "skip"])
    _log(tmp_path / "l.log", [(T0 / 1e9 + 2, "x")])
    ok = _run(tmp_path, "--min-loads", "1", "--run", "t", str(tmp_path / "s"), str(tmp_path / "l.log"))
    assert ok["passes_per_scenario"] == {"mock_dual_arm_shared_group": 2, "mock_dual_arm_workbench": 0}
    assert ok["by_name"]["loads_per_scenario"] == "FAIL"
    absent = _run(tmp_path, "--scenario", "never_run", "--run", "t", str(tmp_path / "s"), str(tmp_path / "l.log"))
    assert absent["by_name"]["loads_per_scenario"] == "FAIL"


def test_apply_rows_must_be_one_valid_row_per_attempt(tmp_path: Path) -> None:
    _soak(tmp_path / "s", [1000, 1000])
    lines = [json.loads(x) for x in (tmp_path / "s/attempts.jsonl").read_text().splitlines()]
    row = lines[0]["apply_rows"][1]
    row["finished_at_ns"] = row["accepted_at_ns"]  # zero-length: invalid
    (tmp_path / "s/attempts.jsonl").write_text("".join(json.dumps(x) + "\n" for x in lines))
    _log(tmp_path / "l.log", [(T0 / 1e9 + 2, "x")])
    r = _run(tmp_path, "--run", "t", str(tmp_path / "s"), str(tmp_path / "l.log"))
    assert r["by_name"]["apply_time_measured"] == "FAIL" and r["attempts_without_one_valid_apply_row"] == 1
    lines[1]["apply_rows"].append(dict(lines[1]["apply_rows"][1]))  # two valid rows: also invalid
    (tmp_path / "s/attempts.jsonl").write_text("".join(json.dumps(x) + "\n" for x in lines))
    assert _run(tmp_path, "--run", "t", str(tmp_path / "s"), str(tmp_path / "l.log"))[
        "attempts_without_one_valid_apply_row"] == 2


def test_budget_compares_unrounded_values(tmp_path: Path) -> None:
    _soak(tmp_path / "s", [1000, 1000])
    lines = [json.loads(x) for x in (tmp_path / "s/attempts.jsonl").read_text().splitlines()]
    for x in lines:  # 1000.00001 ms displays as 1000.0 but exceeds a 1000 ms budget
        x["apply_rows"][1]["finished_at_ns"] = str(int(x["apply_rows"][1]["accepted_at_ns"]) + 1_000_000_010)
    (tmp_path / "s/attempts.jsonl").write_text("".join(json.dumps(x) + "\n" for x in lines))
    _log(tmp_path / "l.log", [(T0 / 1e9 + 2, "x")])
    r = _run(tmp_path, "--max-apply-p95-ms", "1000", "--run", "t", str(tmp_path / "s"), str(tmp_path / "l.log"))
    assert r["by_name"]["apply_p95_ms"] == "FAIL"


def test_participant_count_stays_open_with_reason(tmp_path: Path) -> None:
    _soak(tmp_path / "s", [1000, 1000])
    _log(tmp_path / "l.log", [(T0 / 1e9 + 2, "x")])
    r = _run(tmp_path, "--run", "t", str(tmp_path / "s"), str(tmp_path / "l.log"))
    assert r["by_name"]["participant_count"] == "UNJUDGED" and r["verdict"] == "OPEN"
    assert "cannot measure" in (tmp_path / "report/a2_summary.txt").read_text()
