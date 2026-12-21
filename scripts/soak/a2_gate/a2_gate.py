#!/usr/bin/env python3
"""A2 per-Apply gate analyser (OD-488 (28-30), RELEASE_0_5_0_PLAN "A2 per Apply").

Reads, per transport, the output folder of one
``load_soak.py --cases a ...`` campaign (``attempts.jsonl``) and that cell's
container logs (``docker logs --timestamps`` of the workbench, plus any
launch logs), and writes one table with PASS/FAIL against the budgets given
as flags (none is frozen here):

- Apply time: (end.finished_at_ns - accepted_at_ns) of each measured Load's
  Apply-level row (integer subtraction, then ms), from the attempt's
  ``apply_rows`` (load_soak.py records them); p50, p95, max. A campaign
  without ``apply_rows`` has no Apply time (``load_s`` includes observation
  delay and cannot establish it);
- lost replies: lines ``client will not receive response``;
- ``robot_description`` waits: lines ``Waiting for ... robot_description``;
- ``component_launch_not_settled``: log lines, and attempts whose row names
  the code;
- participant proxy: ROS launch ``process started with pid`` lines per Load
  (per executable) and the peak of processes started in the Load and not yet
  exited. Process identities are a discovery-churn proxy; the exact
  participant count needs an RTPS SPDP capture (DDS) or router session
  evidence (Zenoh) and is reported ``unmeasured``;
- terminal outcomes: every attempt passed (load_soak's outcome).

Per transport, at least --min-loads successful attempts (skips do not count)
of every required Scenario, and exactly one valid Apply row per measured
attempt; budgets compare raw values before rounding. A transport whose log
file is missing or empty, or none of whose log lines falls inside an attempt
window, has its log criteria UNJUDGED (OPEN), never PASS.

Log lines are deduplicated per transport by their text without the docker
timestamp (forwarded copies). A line is attributed to the attempt whose
[start, end] holds its docker timestamp; a line without one counts in the
totals only. Diagnostic patterns (controller_load_timeout, unknown outcome)
are counted, not judged.

Usage:

  python3 scripts/soak/a2_gate/a2_gate.py --out /mnt/nova_ssd/a2/report \\
      --run rmw_fastrtps_cpp /mnt/nova_ssd/a2/fastrtps/soak /mnt/nova_ssd/a2/fastrtps/cell.log \\
      --run rmw_cyclonedds_cpp ... --run rmw_zenoh_cpp ... \\
      [--max-apply-p95-ms 4000] [--max-apply-max-ms 8000] [--max-process-starts-per-load 8]

Verdict per transport: FAIL if a judged criterion fails, else OPEN while a
criterion is unjudged (no budget given, or the participant count, which this
tool cannot measure), else PASS. Exit 1 on any FAIL, 2 on OPEN, 0 on PASS.
Stdlib only.
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
import math
from pathlib import Path
import re
import sys
from typing import Any, Iterable

STAMP = re.compile(r"^(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d+)?)(Z|[+-]\d\d:\d\d) ")
JUDGED = {
    "lost_replies": re.compile(r"client will not receive response"),
    "robot_description_waits": re.compile(r"[Ww]aiting for .{0,40}robot_description"),
    "launch_not_settled": re.compile(r"component_launch_not_settled"),
}
DIAGNOSTIC = {
    "controller_load_timeout": re.compile(r"controller_load_timeout"),
    "unknown_outcome": re.compile(r"outcome_unknown|unknown.outcome"),
}
STARTED = re.compile(r"\[([A-Za-z0-9_.]+?)(?:-\d+)?\]: process started with pid \[(\d+)\]")
EXITED = re.compile(r"\[([A-Za-z0-9_.]+?)(?:-\d+)?\]: process (?:has finished cleanly|has died) \[pid (\d+)")
MEASURED_STEP = "load"


def parse_time(text: str) -> float:
    """Seconds since the epoch of an ISO time; nanosecond fractions cut to µs."""
    text = text.replace("Z", "+00:00")
    head, _, rest = text.partition(".")
    if rest:
        digits = re.match(r"\d+", rest).group(0)
        text = f"{head}.{digits[:6]}{rest[len(digits):]}"
    value = datetime.fromisoformat(text)
    return (value if value.tzinfo else value.replace(tzinfo=timezone.utc)).timestamp()


def percentile(values: list[float], q: float, digits: int | None = 1) -> float | None:
    if not values:
        return None
    ordered = sorted(values)
    # Nearest rank.
    value = ordered[max(0, math.ceil(q * len(ordered)) - 1)]
    return value if digits is None else round(value, digits)


def attempts(folder: Path) -> list[dict[str, Any]]:
    path = folder / "attempts.jsonl"
    return [json.loads(line) for line in path.read_text().splitlines() if line.strip()]


def log_lines(paths: Iterable[Path]) -> list[tuple[float | None, str]]:
    """(docker time or None, text without the stamp), deduplicated by text."""
    seen: set[str] = set()
    out = []
    for path in paths:
        if not path.is_file():
            continue
        with path.open(errors="replace") as f:
            for raw in f:
                line = raw.rstrip("\n")
                match = STAMP.match(line)
                when = parse_time(match.group(1) + match.group(2)) if match else None
                text = line[match.end():] if match else line
                if text in seen:
                    continue
                seen.add(text)
                out.append((when, text))
    return out


def analyse(transport: str, folder: Path, logs: list[Path]) -> dict[str, Any]:
    rows = attempts(folder)
    windows = [(parse_time(r["start"]), parse_time(r["end"])) for r in rows]
    per = [{"case": r["case"], "scenario": r["scenario"], "rep": r["rep"], "outcome": r["outcome"],
            **{k: 0 for k in JUDGED}, "process_starts": {}, "peak_new_processes": 0, "_alive": set()}
           for r in rows]
    totals = {k: 0 for k in (*JUDGED, *DIAGNOSTIC)}
    outside = in_windows = 0
    missing = [str(p) for p in logs if not p.is_file()]
    empty = [str(p) for p in logs if p.is_file() and p.stat().st_size == 0]
    for when, text in log_lines(logs):
        if when is not None and any(a <= when <= b for a, b in windows):
            in_windows += 1
        index = next((i for i, (a, b) in enumerate(windows) if when is not None and a <= when <= b), None)
        hits = [k for k, rx in (*JUDGED.items(), *DIAGNOSTIC.items()) if rx.search(text)]
        for k in hits:
            totals[k] += 1
            if index is not None and k in JUDGED:
                per[index][k] += 1
        if index is None:
            outside += bool(hits)
            continue
        p = per[index]
        if (m := STARTED.search(text)) is not None:
            p["process_starts"][m.group(1)] = p["process_starts"].get(m.group(1), 0) + 1
            p["_alive"].add(m.group(2))
            p["peak_new_processes"] = max(p["peak_new_processes"], len(p["_alive"]))
        elif (m := EXITED.search(text)) is not None:
            p["_alive"].discard(m.group(2))
    for p in per:
        del p["_alive"]

    apply_ms: list[float] = []
    apply_by_scenario: dict[str, list[float]] = {}
    unmeasured = refused = 0
    bad_rows = 0  # measured attempts without exactly one valid Apply row
    for r in rows:
        if "apply_rows" not in r:
            unmeasured += 1
            bad_rows += r["outcome"] != "skip"
            continue
        valid = []
        for a in r["apply_rows"]:
            if a.get("step") != MEASURED_STEP:
                continue
            if (a.get("outcome") != "succeeded" or a.get("accepted_at_ns") is None
                    or a.get("finished_at_ns") is None or int(a["accepted_at_ns"]) >= int(a["finished_at_ns"])):
                refused += 1
                continue
            valid.append((int(a["finished_at_ns"]) - int(a["accepted_at_ns"])) / 1e6)
        if r["outcome"] != "skip" and len(valid) != 1:
            bad_rows += 1
        apply_ms.extend(valid)
        if valid:
            apply_by_scenario.setdefault(r["scenario"], []).extend(valid)
    not_settled_rows = sum("component_launch_not_settled" in json.dumps(r.get("info") or {}) for r in rows)
    starts = [sum(p["process_starts"].values()) for p in per]
    return {
        "transport": transport, "soak": str(folder), "logs": [str(p) for p in logs],
        "attempts": len(rows), "passes": sum(r["outcome"] == "pass" for r in rows),
        "fails": sum(r["outcome"] == "fail" for r in rows), "skips": sum(r["outcome"] == "skip" for r in rows),
        "loads_per_scenario": {s: sum(r["scenario"] == s for r in rows) for s in sorted({r["scenario"] for r in rows})},
        "passes_per_scenario": {s: sum(r["scenario"] == s and r["outcome"] == "pass" for r in rows)
                                for s in sorted({r["scenario"] for r in rows})},
        "log_status": {"missing": missing, "empty": empty, "lines_in_attempt_windows": in_windows},
        "apply_raw": {"p95": percentile(apply_ms, 0.95, None), "max": max(apply_ms, default=None)},
        "attempts_without_one_valid_apply_row": bad_rows,
        "apply_ms": {"n": len(apply_ms), "p50": percentile(apply_ms, 0.5), "p95": percentile(apply_ms, 0.95),
                     "p99": percentile(apply_ms, 0.99), "max": round(max(apply_ms), 1) if apply_ms else None,
                     "not_succeeded": refused, "attempts_without_apply_rows": unmeasured,
                     "by_scenario": {s: {"n": len(v), "p50": percentile(v, 0.5), "p95": percentile(v, 0.95),
                                         "max": round(max(v), 1)} for s, v in sorted(apply_by_scenario.items())}},
        "log_totals": totals, "log_hits_outside_attempts": outside,
        "affected_loads": {k: sum(p[k] > 0 for p in per) for k in JUDGED},
        "launch_not_settled_attempt_rows": not_settled_rows,
        "process_starts_per_load": {"max": max(starts, default=None), "p50": percentile(starts, 0.5)},
        "peak_new_processes_max": max((p["peak_new_processes"] for p in per), default=None),
        "participant_count": "unmeasured (needs RTPS SPDP capture or Zenoh session evidence)",
        "per_attempt": per,
    }


def judge(result: dict[str, Any], args: argparse.Namespace, required: Iterable[str] = ()) -> list[dict[str, Any]]:
    def row(name: str, ok: bool | None, budget: Any, observed: Any) -> dict[str, Any]:
        return {"name": name, "outcome": "UNJUDGED" if ok is None else ("PASS" if ok else "FAIL"),
                "budget": budget, "observed": observed}

    apply = result["apply_ms"]
    totals = result["log_totals"]
    passes = {s: result["passes_per_scenario"].get(s, 0) for s in sorted(required or result["passes_per_scenario"])}
    status = result["log_status"]
    logs_ok = not status["missing"] and not status["empty"] and status["lines_in_attempt_windows"] > 0
    log_evidence = {"missing": status["missing"], "empty": status["empty"],
                    "lines_in_attempt_windows": status["lines_in_attempt_windows"]}

    def log_row(name: str, value: Any, budget: Any, observed: Any) -> dict[str, Any]:
        # Without usable log evidence a log criterion is open, unless it already failed.
        over = value is not None and value > budget
        out_row = row(name, False if over else (True if logs_ok else None), budget, observed)
        if not logs_ok and not over:
            out_row["observed"] = {"value": observed, "log_evidence": log_evidence}
        return out_row

    out = [
        row("terminal_outcomes", result["fails"] == 0, "0 failed attempts", result["fails"]),
        row("loads_per_scenario", bool(passes) and min(passes.values()) >= args.min_loads,
            f">= {args.min_loads} successful attempts per scenario (skips do not count)", passes),
        log_row("lost_replies", totals["lost_replies"], args.max_lost_replies, totals["lost_replies"]),
        log_row("robot_description_waits", totals["robot_description_waits"], args.max_robot_description_waits,
                totals["robot_description_waits"]),
        log_row("launch_not_settled", totals["launch_not_settled"] + result["launch_not_settled_attempt_rows"],
                args.max_launch_not_settled,
                {"log_lines": totals["launch_not_settled"], "attempt_rows": result["launch_not_settled_attempt_rows"]}),
        row("apply_time_measured", apply["n"] > 0 and result["attempts_without_one_valid_apply_row"] == 0,
            "exactly one valid Apply row (succeeded, accepted < finished) per measured attempt",
            {"n": apply["n"], "attempts_without_one_valid_row": result["attempts_without_one_valid_apply_row"]}),
    ]
    raw = result["apply_raw"]
    for name, budget, value in (("apply_p95_ms", args.max_apply_p95_ms, raw["p95"]),
                                ("apply_max_ms", args.max_apply_max_ms, raw["max"])):
        out.append(row(name, None if budget is None else (value is not None and value <= budget), budget,
                       None if value is None else round(value, 1)))
    value, budget = result["process_starts_per_load"]["max"], args.max_process_starts_per_load
    out.append(row("process_starts_per_load",
                   None if budget is None else (False if value is not None and value > budget
                                                else (True if logs_ok and value is not None else None)),
                   budget, value))
    out.append(row("participant_count", None, "frozen per topology (runbook §4)",
                   result["participant_count"] + "; this tool cannot measure it, so the verdict stays OPEN"))
    return out


def render(results: list[dict[str, Any]]) -> str:
    head = (f"{'transport':20s} {'att':>4s} {'fail':>4s} {'apply n':>7s} {'p50 ms':>8s} {'p95 ms':>8s} "
            f"{'max ms':>8s} {'lost':>5s} {'rd':>4s} {'unset':>5s} {'starts':>6s} {'peak':>4s}  verdict")
    lines = ["A2 per-Apply gate", "", head]
    for r in results:
        a, t = r["apply_ms"], r["log_totals"]
        lines.append(f"{r['transport']:20s} {r['attempts']:4d} {r['fails']:4d} {a['n']:7d} {a['p50']!s:>8s} "
                     f"{a['p95']!s:>8s} {a['max']!s:>8s} {t['lost_replies']:5d} {t['robot_description_waits']:4d} "
                     f"{t['launch_not_settled'] + r['launch_not_settled_attempt_rows']:5d} "
                     f"{r['process_starts_per_load']['max']!s:>6s} {r['peak_new_processes_max']!s:>4s}  {r['verdict']}")
    lines += ["", "lost = 'client will not receive response' lines; rd = robot_description waits; "
              "unset = component_launch_not_settled (log lines + attempt rows);",
              "starts = most ROS process starts in one Load; peak = most of them alive at once "
              "(participant proxy; exact count unmeasured).", ""]
    for r in results:
        lines.append(f"[{r['transport']}]")
        for c in r["checks"]:
            lines.append(f"  {c['outcome']:8s} {c['name']}: budget {c['budget']}, observed "
                         f"{json.dumps(c['observed'], default=str)}")
        lines.append(f"  diagnostics: controller_load_timeout {r['log_totals']['controller_load_timeout']}, "
                     f"unknown outcome {r['log_totals']['unknown_outcome']}; affected loads "
                     f"{json.dumps(r['affected_loads'])}; hits outside attempts {r['log_hits_outside_attempts']}")
    return "\n".join(lines) + "\n"


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run", action="append", nargs="+", required=True, metavar="ARG",
                    help="TRANSPORT SOAK_OUT_DIR LOG [LOG ...] (repeat per transport)")
    ap.add_argument("--out", required=True)
    ap.add_argument("--scenario", action="append", default=[],
                    help="a required Scenario id (repeat); default: every Scenario any transport attempted")
    ap.add_argument("--min-loads", type=int, default=20, help="Loads per transport and Scenario")
    ap.add_argument("--max-lost-replies", type=int, default=0)
    ap.add_argument("--max-robot-description-waits", type=int, default=0)
    ap.add_argument("--max-launch-not-settled", type=int, default=0)
    ap.add_argument("--max-apply-p95-ms", type=float, default=None, help="unjudged when omitted")
    ap.add_argument("--max-apply-max-ms", type=float, default=None, help="unjudged when omitted")
    ap.add_argument("--max-process-starts-per-load", type=int, default=None, help="unjudged when omitted")
    args = ap.parse_args(argv)
    for run in args.run:
        if len(run) < 3:
            ap.error("--run takes TRANSPORT SOAK_OUT_DIR LOG [LOG ...]")
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    results = []
    # Required scenarios: the flag, else every Scenario any transport attempted.
    required = sorted(set(args.scenario) | (set() if args.scenario else
                     {r["scenario"] for _, folder, *_ in args.run for r in attempts(Path(folder))}))
    for transport, folder, *logs in args.run:
        result = analyse(transport, Path(folder), [Path(p) for p in logs])
        result["checks"] = judge(result, args, required)
        outcomes = {c["outcome"] for c in result["checks"]}
        # A measurement left without a budget or without evidence is open, never a pass (runbook §5).
        result["verdict"] = "FAIL" if "FAIL" in outcomes else ("OPEN" if "UNJUDGED" in outcomes else "PASS")
        results.append(result)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    (out / "a2_summary.json").write_text(json.dumps({"results": results}, indent=1, default=str))
    text = render(results)
    (out / "a2_summary.txt").write_text(text)
    print(text)
    verdicts = {r["verdict"] for r in results}
    return 1 if "FAIL" in verdicts else (2 if "OPEN" in verdicts else 0)


if __name__ == "__main__":
    sys.exit(main())
