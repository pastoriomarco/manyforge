#!/usr/bin/env python3
"""History queue load gate (ENGINE-REBUILD-REVIEW §8.5, OD-494 (14)).

Drives a running workbench (Mock lane) through the Composer REST API the GUI
uses, with load_soak.py's steps. For each phase it runs one generated
Scenario (build_scenarios.py) for ``--minutes``:

  io_write  history_io_write_loop: a tight Set output loop on a Mock I/O bank
  wait      history_wait_loop: a loop of waits on an input that is already true

Per phase: Reset (if a cycle is left) -> New -> Load -> Prepare all -> Enable
all; History drained (queue empty, no write in flight), then the baseline;
Execute and Start; every ``--sample-s`` the History health, the run state
and, every ``--size-every`` samples, the payload size of a few of the newest
records; at the end Reset (the run's Program Stop), History drained again,
then the final reads. ``latency_motion`` is not run here (RUN.md: the
latency suite, after both phases).

What the API exposes and how each side is counted:

- produced: the History writer's own counters (``/api/execution/history/
  health``): ``accepted_count`` (records it queued) + ``overflow_count``
  (records it dropped because its queue was full), deltas over the phase;
- stored: the History store's newest ``sequence`` (``/api/execution/history``,
  SQLite AUTOINCREMENT), delta over the phase; with the per-partition
  retained + pruned counts and bytes of the page's ``retention`` as the
  breakdown (``change_log`` rows come from the Manager, not the writer);
- queue high-water: the highest ``queue_depth`` seen by sampling (the writer
  keeps no high-water mark, so a peak between samples is missed);
- event rate: ``delivered_count`` delta per second, overall and per sample;
- event size: stored bytes per record per partition (retention deltas) and
  the JSON size of sampled records' payloads (the REST form) per event type;
- commit latency: NOT exposed (no stored-at time on a record, no latency in
  the health); reported as not observable;
- OD-215 Halt: a Stop event in the phase's History whose source label is
  ``disk_cannot_keep_records`` (disk_check.py HALT_SOURCE_LABEL), or the run
  seen ``halted``.

Criteria per phase: run_kept_running, drained,
no_queue_overflow (overflow_count delta 0, no ``historian_records_lost``
record, no ``historian_queue_overflow`` error seen), no_delivery_failure,
no_od215_halt, history_count_equals_produced (stored == produced and no
duplicate), same_application_start, and workload_progressed (run-specific
History evidence sampled after drain). Missing progress evidence below one
count window is UNJUDGED. For phases of at least 20 seconds the independent
historian_arrivals_sustained check looks for aggregate growth in the last
quarter. A run under 30 minutes is labelled
``diagnostic`` (summary ``kind``), not release. ``metrics.burst`` reports the
first-interval, first-second and max sampled arrival rate (accepted + overflow)
and delivered rate, and between which samples the first overflow showed; health
is sampled before and after the run POST and every 0.1 s for the first second.
These are historian-side arrivals, not producer demand.

Output in ``--out``: ``samples-<phase>.jsonl`` (bounded by
``--max-output-mb`` in total), ``summary.json``, ``summary.txt``. Stdlib only.

  python3 scripts/soak/history_load/history_load.py --base-url http://127.0.0.1:3000 \\
      --out /mnt/nova_ssd/gate/history-load --minutes 30
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import socket
import sys
import time
from typing import Any, Callable
from urllib.parse import urlencode

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import load_soak as soak  # noqa: E402

PHASES = {"io_write": "history_io_write_loop", "wait": "history_wait_loop"}
# The workbench's view of this folder (its /workspace is the checkout).
DEFAULT_SCENARIO_ROOT = "/workspace/scripts/soak/history_load"
DISK_HALT_LABEL = "disk_cannot_keep_records"
RELEASE_MINUTES = 30.0
OVERFLOW_CODE = "historian_queue_overflow"
COUNTERS = ("accepted_count", "delivered_count", "duplicate_count", "overflow_count", "delivery_failure_count")
COUNT_WINDOW_S = 5.0
SUSTAINED_WINDOW_S = 4 * COUNT_WINDOW_S
PROGRESS_PAGE_LIMIT = 8
PROGRESS_PAGES_PER_BOUNDARY = 2


class GateError(Exception):
    def __init__(self, step: str, info: Any):
        super().__init__(step)
        self.step = step
        self.info = info


def read(path: str) -> Any:
    st, js = soak.get(path)
    if st != 200:
        raise GateError(f"GET {path}", {"http": st, "error": soak.err(js)})
    return js


# ---------------------------------------------------------------- History reads

def health() -> dict[str, Any]:
    return read("/api/execution/history/health")


def newest() -> tuple[int, Any]:
    """The store's newest sequence and the page's retention; a page the
    store's scan bound ended can be empty: its cursor says where to read on."""
    before: Any = None
    while True:
        page = read("/api/execution/history?limit=1" + (f"&before_sequence={before}" if before else ""))
        before = page.get("next_before_sequence")
        if page.get("events") or not before:
            return max((int(row["sequence"]) for row in page.get("events") or ()), default=0), page.get("retention")


def history_after(query: str, after: int) -> list[dict[str, Any]]:
    """Summary rows of ``query`` newer than sequence ``after``, newest first."""
    rows: list[dict[str, Any]] = []
    before: Any = None
    while True:
        page = read(f"/api/execution/history?{query}&limit=32" + (f"&before_sequence={before}" if before else ""))
        events = page.get("events") or []
        rows.extend(row for row in events if int(row["sequence"]) > after)
        before = page.get("next_before_sequence")
        if not before or int(before) <= after or (events and min(int(r["sequence"]) for r in events) <= after):
            return rows


def payload(sequence: int) -> Any:
    return read(f"/api/execution/history/{sequence}")["event"]["payload"]


def progress_samples(start_id: str, run_id: str, event_type: str, lo: int, hi: int,
                     node: str | None = None) -> set[int]:
    """Bounded samples at the initial and newest retained phase boundaries."""
    query = {"application_start_id": start_id, "program_run_id": run_id,
             "event_types": event_type, "limit": PROGRESS_PAGE_LIMIT}
    if node is not None:
        query["node_instance_id"] = node
    sequences: set[int] = set()
    for direction, initial in (("after", lo), ("before", hi + 1)):
        cursor = initial
        for _ in range(PROGRESS_PAGES_PER_BOUNDARY):
            page = read("/api/execution/history?" + urlencode({
                **query, f"{direction}_sequence": cursor,
            }))
            for row in page.get("events") or []:
                seq = int(row["sequence"])
                if (lo < seq <= hi and row.get("application_start_id") == start_id
                        and row["event"]["event_type"] == event_type):
                    sequences.add(seq)
            continuation = page.get(f"next_{direction}_sequence")
            if continuation is None or not lo < int(continuation) <= hi:
                break
            next_cursor = int(continuation)
            if (direction == "after" and next_cursor <= cursor
                    or direction == "before" and next_cursor >= cursor):
                break
            cursor = next_cursor
    return sequences


def workload_progress(phase: str, start_id: str, run_id: str, lo: int, hi: int,
                      duration: float) -> dict[str, Any]:
    observed: dict[str, Any] = {"application_start_id": start_id, "program_run_id": run_id}
    if phase == "wait":
        rows = progress_samples(start_id, run_id, "program_node_counts", lo, hi)
        successes = []
        for sequence in sorted(rows):
            body = payload(sequence)
            if body.get("application_start_id") != start_id or str(body.get("program_run_id")) != str(run_id):
                continue
            for node in body.get("nodes") or []:
                count = node.get("succeeded")
                if node.get("node_instance_id") == "wait_part" and type(count) is int and count > 0:
                    successes.append({"sequence": sequence, "succeeded": count})
        observed.update(sampled_count_rows=len(rows), positive_wait_counts=successes)
        expected = "positive wait_part succeeded count in this run's History"
        ok = bool(successes)
    else:
        attempts: dict[str, list[int]] = {}
        sampled: dict[str, int] = {}
        for node in ("clamp_on", "clamp_off"):
            rows = progress_samples(start_id, run_id, "program_node_attempt_finished", lo, hi, node)
            sampled[node] = len(rows)
            attempts[node] = []
            seen_attempts = set()
            for sequence in sorted(rows):
                body = payload(sequence)
                attempt = body.get("attempt") or {}
                attempt_id = attempt.get("node_attempt_id")
                if (body.get("subject") == "io.set_output" and body.get("outcome") == "succeeded"
                        and str(attempt.get("program_run_id")) == str(run_id)
                        and attempt.get("node_instance_id") == node
                        and attempt_id is not None and str(attempt_id) not in seen_attempts):
                    attempts[node].append(sequence)
                    seen_attempts.add(str(attempt_id))
        observed.update(sampled_attempt_rows=sampled, succeeded_attempt_sequences=attempts)
        expected = "at least two full succeeded attempts each for clamp_on and clamp_off in this run"
        ok = all(len(rows) >= 2 for rows in attempts.values())
    return check("workload_progressed", ok if ok or duration >= COUNT_WINDOW_S else None, expected, observed)


def partitions(retention: Any) -> dict[str, list[int]]:
    """partition -> [retained + pruned count, retained + pruned bytes]."""
    out: dict[str, list[int]] = {}
    for part in (retention or {}).get("partitions") or []:
        out[part["partition"]] = [int(part.get("retained_count") or 0) + int(part.get("pruned_count") or 0),
                                  int(part.get("retained_bytes") or 0) + int(part.get("pruned_bytes") or 0)]
    return out


def drain(bound_s: float) -> tuple[bool, dict[str, Any]]:
    deadline = time.monotonic() + bound_s
    while True:
        h = health()
        if int(h["queue_depth"]) == 0 and not h.get("write_in_flight"):
            return True, h
        if time.monotonic() > deadline:
            return False, h
        time.sleep(0.2)


# ---------------------------------------------------------------- statistics

def bucket(size: int) -> str:
    edge = 64
    while size > edge:
        edge *= 2
    return f"<={edge}"


def percentile(values: list[float], q: float) -> float | None:
    if not values:
        return None
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(q * (len(ordered) - 1) + 0.5))]


class Sizes:
    """Payload JSON sizes per event type: count, sum, max, log2 buckets."""

    def __init__(self) -> None:
        self.by_type: dict[str, dict[str, Any]] = {}

    def add(self, event_type: str, size: int) -> None:
        row = self.by_type.setdefault(event_type, {"n": 0, "sum": 0, "max": 0, "buckets": {}})
        row["n"] += 1
        row["sum"] += size
        row["max"] = max(row["max"], size)
        row["buckets"][bucket(size)] = row["buckets"].get(bucket(size), 0) + 1

    def summary(self) -> dict[str, Any]:
        return {t: {**r, "mean": round(r["sum"] / r["n"], 1)} for t, r in sorted(self.by_type.items())}


class Burst:
    """Health samples (time, accepted + overflow, delivered, overflow) from just
    before the run POST on. These are historian-side arrivals, not producer
    demand: a record the writer never saw is not in them."""

    def __init__(self, h0: dict[str, Any]):
        self.h0 = h0
        self.rows: list[tuple[float, int, int, int]] = []

    def add(self, t: float, h: dict[str, Any]) -> None:
        self.rows.append((t, int(h["accepted_count"]) + int(h["overflow_count"]),
                          int(h["delivered_count"]), int(h["overflow_count"])))

    def produced(self, row: tuple[float, int, int, int]) -> int:
        return row[1] - (int(self.h0["accepted_count"]) + int(self.h0["overflow_count"]))

    def progressed(self, t0: float) -> bool:
        """Produced > 0 and still increasing in the last quarter of the phase."""
        rows = [r for r in self.rows if r[0] >= t0]
        if len(rows) < 2:
            return False
        cut = t0 + 0.75 * (rows[-1][0] - t0)
        ref = next((r for r in reversed(rows) if r[0] <= cut), None)
        return ref is not None and self.produced(rows[-1]) > 0 and rows[-1][1] > ref[1]

    def summary(self) -> dict[str, Any]:
        rows = self.rows
        if len(rows) < 2:
            return {"samples": len(rows)}

        def rate(a: tuple[float, int, int, int], b: tuple[float, int, int, int]) -> dict[str, Any]:
            dt = max(b[0] - a[0], 1e-9)
            return {"dt_s": round(dt, 3), "arrivals_per_s": round((b[1] - a[1]) / dt, 1),
                    "delivered_per_s": round((b[2] - a[2]) / dt, 1)}

        within = [r for r in rows if r[0] - rows[0][0] <= 1.0]
        pairs = [(a, b) for a, b in zip(rows, rows[1:]) if b[0] > a[0]]
        first = next(((a, b) for a, b in pairs if a[1] != b[1] or a[2] != b[2]), None)
        out: dict[str, Any] = {
            "samples": len(rows),
            "first_interval": rate(rows[0], rows[1]),
            "first_second": rate(rows[0], within[-1]) if len(within) > 1 else None,
            "max_arrivals_per_s": max((rate(a, b)["arrivals_per_s"] for a, b in pairs), default=None),
            "max_delivered_per_s": max((rate(a, b)["delivered_per_s"] for a, b in pairs), default=None),
            "first_arrival_after_s": round(first[0][0] - rows[0][0], 3) if first else None,
            "first_overflow_between_s": None,
            "note": "historian-side arrivals (accepted + overflow), not producer demand",
        }
        base = int(self.h0["overflow_count"])
        for a, b in zip(rows, rows[1:]):
            if b[3] > base:
                out["first_overflow_between_s"] = [round(a[0] - rows[0][0], 3), round(b[0] - rows[0][0], 3)]
                break
        return out


class Output:
    """Sample rows, bounded in total; rows past the bound are counted, not written."""

    def __init__(self, out: Path, cap_bytes: int):
        self.out = out
        self.left = cap_bytes
        self.dropped = 0

    def write(self, name: str, row: dict[str, Any]) -> None:
        line = json.dumps(row, default=str, sort_keys=True) + "\n"
        if len(line) > self.left:
            self.dropped += 1
            return
        with (self.out / name).open("a") as f:
            f.write(line)
        self.left -= len(line)


# ---------------------------------------------------------------- one phase

def check(name: str, ok: bool | None, expected: Any, observed: Any) -> dict[str, Any]:
    outcome = "UNJUDGED" if ok is None else "PASS" if ok else "FAIL"
    return {"name": name, "outcome": outcome, "expected": expected, "observed": observed}


def verdict(outcomes: list[str]) -> str:
    if not outcomes or "FAIL" in outcomes:
        return "FAIL"
    return "UNJUDGED" if "UNJUDGED" in outcomes else "PASS"


def load(path: str, action_timeout: float) -> None:
    cycle = read("/api/cycle/status")
    if cycle.get("program_run_id") is not None or cycle.get("state") != "idle_after_reset":
        soak.reset_cycle()
    soak.do_new()
    st, js = soak.apply_command("/api/scenario/load", {"path": path, "discard_unsaved": True}, timeout=400)
    soak.load_outcome("load", st, js)
    soak.bring_up({}, action_timeout)


def start(bound_s: float, probe: Callable[[], Any] = lambda: None) -> str:
    """Execute, then Start every ready group until the run is running.
    ``probe`` samples History health before and after each step."""
    probe()
    run_id = soak.start_run()
    probe()
    deadline = time.monotonic() + bound_s
    while True:
        run = soak.run_status(run_id)
        if run.get("state") not in soak.ACTIVE_RUN:
            raise GateError("start", {"run_state": run.get("state"), "reason_code": run.get("reason_code")})
        cc = soak.controls(run_id)
        # A failed read is a read error, never an empty selection.
        groups = ((cc or {}).get("execution_selections") or {}).get("groups") or []
        ready = [g["group_id"] for g in groups if g.get("start_allowed") and g.get("state") == "ready"]
        if cc is not None and ready:
            soak.motion_start(run_id, cc, ready)
            probe()
        elif cc is not None and run.get("state") == "running" and groups \
                and all(g.get("state") == "running" for g in groups):
            return run_id
        if time.monotonic() > deadline:
            raise GateError("start", {"run_state": run.get("state"), "groups": groups,
                                      "controls_read": "failed" if cc is None else "ok"})
        time.sleep(0.1)
        probe()


def run_phase(phase: str, args: argparse.Namespace, output: Output,
              clock: Callable[[], float] = time.monotonic, sleep: Callable[[float], None] = time.sleep) -> dict[str, Any]:
    path = f"{args.scenario_root.rstrip('/')}/{PHASES[phase]}.scenario"
    result: dict[str, Any] = {"phase": phase, "scenario_path": path, "minutes": args.minutes}
    load(path, args.action_timeout)
    start_id = read("/api/runtime")["application_start_id"]
    drained, h0 = drain(args.drain_s)
    seq0, ret0 = newest()
    result["baseline"] = {"health": h0, "sequence": seq0, "drained": drained}
    burst = Burst(h0)
    run_id = start(args.action_timeout, lambda: burst.add(clock(), health()))
    result["program_run_id"] = run_id
    t0 = clock()
    end = t0 + args.minutes * 60
    sizes = Sizes()
    depth_max, depth_samples, rates, states, errors = 0, [], [], set(), set()
    last = (t0, int(h0["delivered_count"]))
    n = regular = 0
    ended_early: dict[str, Any] | None = None
    while clock() < end:
        # 0.1 s for the first second after the run started, then the normal cadence.
        fast = clock() - t0 < 1.0
        sleep(min(0.1, args.sample_s) if fast else args.sample_s)
        n += 1
        h = health()
        run = soak.run_status(run_id)
        now = clock()
        burst.add(now, h)
        if not fast:
            regular += 1
        depth = int(h["queue_depth"])
        depth_max = max(depth_max, depth)
        depth_samples.append(depth)
        rate = (int(h["delivered_count"]) - last[1]) / max(now - last[0], 1e-9)
        rates.append(rate)
        last = (now, int(h["delivered_count"]))
        states.add(run.get("state"))
        code = (h.get("error") or {}).get("code")
        if code:
            errors.add(code)
        row = {"t_s": round(now - t0, 2), "queue_depth": depth, "queue_capacity": h.get("queue_capacity"),
               "write_in_flight": h.get("write_in_flight"), "available": h.get("available"),
               "error_code": code, "rate_per_s": round(rate, 1), "run_state": run.get("state"),
               **{k: h.get(k) for k in COUNTERS}}
        if args.size_sample and n % args.size_every == 0:
            page = read("/api/execution/history?limit=32")
            events = page.get("events") or []
            step = max(1, len(events) // args.size_sample)
            for summary in events[::step][: args.size_sample]:
                size = len(json.dumps(payload(int(summary["sequence"])), separators=(",", ":"),
                                      ensure_ascii=False).encode())
                sizes.add(summary["event"]["event_type"], size)
        output.write(f"samples-{phase}.jsonl", row)
        if not fast and regular % max(1, int(60 / args.sample_s)) == 0:
            print(f"{time.strftime('%H:%M:%S')} {phase} t={row['t_s']:.0f}s depth={depth}/{h.get('queue_capacity')} "
                  f"rate={rate:.0f}/s overflow={h.get('overflow_count')} run={run.get('state')}", flush=True)
        if run.get("state") != "running":
            ended_early = {"t_s": row["t_s"], "state": run.get("state"), "reason_code": run.get("reason_code")}
            break
    duration = clock() - t0
    sustained = burst.progressed(t0)
    soak.reset_cycle()
    drained_end, h1 = drain(args.drain_s)
    seq1, ret1 = newest()
    end_id = read("/api/runtime")["application_start_id"]
    progress = workload_progress(phase, start_id, run_id, seq0, seq1, duration)

    delta = {k: int(h1[k]) - int(h0[k]) for k in COUNTERS}
    produced = delta["accepted_count"] + delta["overflow_count"]
    stored = seq1 - seq0
    p0, p1 = partitions(ret0), partitions(ret1)
    by_partition = {name: {"records": p1[name][0] - p0.get(name, [0, 0])[0],
                           "bytes": p1[name][1] - p0.get(name, [0, 0])[1]} for name in p1}
    for row in by_partition.values():
        row["bytes_per_record"] = round(row["bytes"] / row["records"], 1) if row["records"] > 0 else None
    lost = history_after("event_types=historian_records_lost", seq0)
    disk_halts = []
    for row in history_after("event_types=stop_event_accepted", seq0):
        journal = payload(int(row["sequence"])).get("journal_payload") or {}
        if journal.get("source_label") == DISK_HALT_LABEL:
            disk_halts.append({"sequence": row["sequence"], "event_id": journal.get("event_id")})
    if "halted" in states:
        disk_halts.append({"run_state": "halted"})

    result.update({
        "duration_s": round(duration, 1), "samples": n, "ended_early": ended_early,
        "final": {"health": h1, "sequence": seq1, "drained": drained_end},
        "counter_deltas": delta, "produced": produced, "stored": stored,
        "stored_by_partition": by_partition,
        "metrics": {
            "event_rate_per_s": round(delta["delivered_count"] / duration, 1) if duration > 0 else None,
            "sample_rate_per_s": {"p50": percentile(rates, 0.5), "p95": percentile(rates, 0.95),
                                  "max": max(rates, default=None)},
            "burst": burst.summary(),
            "historian_arrivals_still_increasing": sustained,
            "queue_high_water_sampled": depth_max,
            "queue_depth_sampled": {"p50": percentile(depth_samples, 0.5), "p95": percentile(depth_samples, 0.95)},
            "queue_capacity": h1.get("queue_capacity"),
            "payload_json_bytes_sampled": sizes.summary(),
            "commit_latency": "not observable through the API "
                              "(no stored-at time, no latency in History health)",
        },
        "historian_records_lost": len(lost),
        "od215_halts": disk_halts,
        "run_states_seen": sorted(s for s in states if s),
        "health_error_codes_seen": sorted(errors),
    })
    result["checks"] = [
        check("run_kept_running", ended_early is None, "run state running for the whole phase", ended_early),
        check("drained", drained and drained_end, "History queue empty before the baseline and at the end",
              {"before": drained, "after": drained_end}),
        check("no_queue_overflow", delta["overflow_count"] == 0 and not lost and OVERFLOW_CODE not in errors,
              {"overflow_count_delta": 0, "historian_records_lost": 0},
              {"overflow_count_delta": delta["overflow_count"], "historian_records_lost": len(lost),
               "error_codes": sorted(errors)}),
        check("no_delivery_failure", delta["delivery_failure_count"] == 0, 0, delta["delivery_failure_count"]),
        check("no_od215_halt", not disk_halts, [], disk_halts),
        check("history_count_equals_produced", stored == produced and delta["duplicate_count"] == 0,
              {"stored": "== produced", "duplicate_count_delta": 0},
              {"stored": stored, "produced": produced, "duplicate_count_delta": delta["duplicate_count"],
               "delivered_delta": delta["delivered_count"]}),
        check("same_application_start", start_id == end_id, start_id, end_id),
        progress,
    ]
    if duration >= SUSTAINED_WINDOW_S:
        result["checks"].append(check(
            "historian_arrivals_sustained", sustained, "aggregate arrivals still increasing in the last quarter",
            {"produced": produced, "samples": n, "still_increasing": sustained},
        ))
    result["verdict"] = verdict([c["outcome"] for c in result["checks"]])
    return result


# ---------------------------------------------------------------- summary

def render(summary: dict[str, Any]) -> str:
    kind = ("" if summary["kind"] == "release"
            else " (DIAGNOSTIC: --minutes < 30, not a release result)")
    lines = [f"History queue load gate: {summary['verdict']}{kind}",
             f"machine {summary['machine']}  commit {summary['commit']}  base {summary['base_url']}", ""]
    for r in summary["phases"]:
        lines.append(f"[{r['phase']}] {r.get('verdict', 'FAIL')}  ({r.get('scenario_path')})")
        if "error" in r:
            lines.append(f"  error: {r['error']}")
            continue
        m = r["metrics"]
        lines.append(f"  duration {r['duration_s']} s, samples {r['samples']}, produced {r['produced']}, "
                     f"stored {r['stored']}, deltas {json.dumps(r['counter_deltas'])}")
        lines.append(f"  event rate {m['event_rate_per_s']}/s (samples p50 {m['sample_rate_per_s']['p50']}, "
                     f"max {m['sample_rate_per_s']['max']}); queue high-water (sampled) "
                     f"{m['queue_high_water_sampled']}/{m['queue_capacity']}")
        for name, part in sorted(r["stored_by_partition"].items()):
            if part["records"]:
                lines.append(f"  partition {name}: {part['records']} records, {part['bytes_per_record']} B/record")
        for t, s in m["payload_json_bytes_sampled"].items():
            lines.append(f"  payload {t}: n={s['n']} mean={s['mean']} max={s['max']} {json.dumps(s['buckets'])}")
        b = m["burst"]
        if b.get("first_interval"):
            lines.append(f"  burst (historian-side arrivals/s, not producer demand): first interval "
                         f"{b['first_interval']['arrivals_per_s']} (dt {b['first_interval']['dt_s']} s), first second "
                         f"{(b['first_second'] or {}).get('arrivals_per_s')}, max {b['max_arrivals_per_s']}; delivered/s "
                         f"first interval {b['first_interval']['delivered_per_s']}, first second "
                         f"{(b['first_second'] or {}).get('delivered_per_s')}, max {b['max_delivered_per_s']}; "
                         f"first overflow between {b['first_overflow_between_s']} s after the pre-run sample")
        lines.append(f"  commit latency: {m['commit_latency']}")
        for c in r["checks"]:
            lines.append(f"  {c['outcome']}  {c['name']}: observed {json.dumps(c['observed'], default=str)}")
    lines += ["", "latency_motion (and the Stop path against 0.4.2): run separately, see RUN.md; "
              "not part of this verdict."]
    if summary.get("samples_dropped"):
        lines.append(f"sample rows not written (output bound): {summary['samples_dropped']}")
    return "\n".join(lines) + "\n"


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--base-url", default=soak.BASE, help="Composer (GUI) URL of the workbench")
    ap.add_argument("--out", required=True)
    ap.add_argument("--minutes", type=float, default=30.0, help="per phase")
    ap.add_argument("--phases", nargs="*", default=list(PHASES), choices=list(PHASES))
    ap.add_argument("--scenario-root", default=DEFAULT_SCENARIO_ROOT,
                    help="the generated Scenario folders as the workbench sees them")
    ap.add_argument("--sample-s", type=float, default=5.0)
    ap.add_argument("--size-sample", type=int, default=4, help="records whose payload size is read per size sample")
    ap.add_argument("--size-every", type=int, default=6, help="a size sample every N samples")
    ap.add_argument("--drain-s", type=float, default=120.0, help="bound for the History queue to empty")
    ap.add_argument("--action-timeout", type=float, default=180.0)
    ap.add_argument("--max-output-mb", type=float, default=20.0, help="bound of the sample files in total")
    ap.add_argument("--machine", default=socket.gethostname())
    ap.add_argument("--commit", default="unknown", help="the workbench's commit")
    args = ap.parse_args(argv)
    if args.minutes <= 0 or args.sample_s <= 0 or args.size_every < 1 or args.size_sample < 0:
        ap.error("--minutes and --sample-s must be positive, --size-every >= 1, --size-sample >= 0")
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    soak.BASE = args.base_url.rstrip("/")
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    output = Output(out, int(args.max_output_mb * 1024 * 1024))
    phases = []
    for phase in args.phases:
        try:
            phases.append(run_phase(phase, args, output))
        except (GateError, soak.StepFailed) as error:
            phases.append({"phase": phase, "verdict": "FAIL", "error": {"step": error.step, "info": error.info}})
        print(f"{time.strftime('%H:%M:%S')} {phase}: {phases[-1]['verdict']}", flush=True)
    summary = {"verdict": verdict([p["verdict"] for p in phases]),
               "kind": "release" if args.minutes >= RELEASE_MINUTES else "diagnostic",
               "machine": args.machine, "commit": args.commit, "base_url": soak.BASE,
               "samples_dropped": output.dropped, "phases": phases}
    (out / "summary.json").write_text(json.dumps(summary, indent=1, default=str))
    text = render(summary)
    (out / "summary.txt").write_text(text)
    print(text)
    return 0 if summary["verdict"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
