#!/usr/bin/env python3
"""Latency budgets of 0.4.0 against 0.3.1 (OD-441, plan SA.2).

A budget is a limit in this test, never a time limit in the product. Both
sides are measured on the same machine, under the same condition, by the same
harness (latency_harness.py), so a slower or loaded machine moves both sides
alike and cannot fail a budget by itself (OD-240). Several results files per
side (the A B B A order) are merged sample by sample.

Relative budget, per figure ("not noticeably slower"):
  p50   FAIL when new.p50 > base.p50 + max(--rel-p50 x base.p50, --abs-p50-ms)
        (default 10 % or 2 ms, whichever is larger)
  p95   FAIL when new.p95 > base.p95 + max(--rel-p95 x base.p95, --abs-p95-ms)
        (default 15 % or 5 ms)
  p99, max: reported, never decisive (a handful of samples at n = 200).
  A failed attempt (refused, no effect) ranks as +inf: a percentile that falls
  on one has no figure, which FAILS on the new side and gives "no baseline" on
  the base side.
  With --aa (a second, independent 0.3.1 run on the same machine), the
  relative margins become at least twice the A/A difference of that figure
  (MS-4), so the budget is never tighter than the rig's own noise.
Derived figure motion_jitter: p95 - p50 and p99 - p50 of motion_reaction;
  FAIL when the new p95 - p50 exceeds the base one by more than
  max(--rel-jitter x base, --abs-jitter-ms) (default 25 % or 5 ms).

Absolute budget (E6, 0.4.0 only): edge_to_node_e6 p99 <= --e6-p99-ms
  (default 10 ms: the old tick period, which E6 replaces; the figure includes
  the Mock input's HTTP ingress, so it is an upper bound).

Engine figures (--engine, program_engine_perf_reaction, same machine): the
  motion branch's reaction with background loops, several runs or an instant
  chain beside it, against the same reaction alone: FAIL when a loaded p99
  exceeds alone.p99 + --engine-abs-ms (default 1 ms). It is the measured
  answer to D7 and D19 (whether a serving order or a loop per run is needed).

Usage:
  compare_latency.py --base 0.3.1-a.json [--base 0.3.1-b.json] \
      --new 0.4.0-a.json [--new 0.4.0-b.json] [--aa 0.3.1-c.json] [--engine engine.json]
Exit status 1 when a budget fails, 3 when a figure is missing, has too few
attempts or no baseline (nothing failed, but the gate is not passed), 2 on
unusable input.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
import latency_results  # noqa: E402

RELATIVE = ("edge_reaction", "motion_reaction", "chain_first_request", "stop", "scale")
MIN_ATTEMPTS = 100
ENGINE_LOADED = ("engine.background_loops", "engine.several_runs",
                 "engine.background_and_runs", "engine.instant_chain_sibling")


def ms(value: float | None) -> str:
    return "  none" if value is None else f"{value / 1e6:8.3f}"


def merged(paths: list[Path]) -> dict[str, Any]:
    return latency_results.merge([latency_results.load(p) for p in paths])


def aa_noise(base: dict[str, Any], aa: dict[str, Any] | None, name: str, q: str) -> float:
    """Relative A/A difference of one percentile (0 without --aa)."""
    if aa is None or name not in aa["figures"] or name not in base["figures"]:
        return 0.0
    a, b = base["figures"][name][q], aa["figures"][name][q]
    if not a or b is None:
        return 0.0
    return abs(b - a) / a


def relative_rows(base, new, aa, args) -> list[tuple[str, str, str]]:
    rows = []
    for name in RELATIVE:
        old, cur = base["figures"].get(name), new["figures"].get(name)
        if old is None or cur is None:
            rows.append((name, "MISSING", f"base {'yes' if old else 'no'}, new {'yes' if cur else 'no'}"))
            continue
        if old["attempts"] < MIN_ATTEMPTS or cur["attempts"] < MIN_ATTEMPTS:
            rows.append((name, "TOO FEW", f"attempts base {old['attempts']}, new {cur['attempts']} "
                                          f"(< {MIN_ATTEMPTS})"))
            continue
        verdicts = []
        for q, rel, floor in (("p50", args.rel_p50, args.abs_p50_ms), ("p95", args.rel_p95, args.abs_p95_ms)):
            margin_rel = max(rel, 2.0 * aa_noise(base, aa, name, q))
            if old[q] is None:
                verdicts.append((q, "NO BASELINE", f"base {q} falls on a failed attempt"))
                continue
            limit = old[q] + max(margin_rel * old[q], floor * 1e6)
            if cur[q] is None:
                verdicts.append((q, "FAIL", f"new {q} falls on a failed attempt "
                                            f"(failed {cur['failed']} of {cur['attempts']})"))
            else:
                verdicts.append((q, "FAIL" if cur[q] > limit else "pass",
                                 f"base {ms(old[q])} new {ms(cur[q])} limit {ms(limit)} ms "
                                 f"(margin {margin_rel:.0%} / {floor:g} ms)"))
        detail = "; ".join(f"{q} {text}" for q, _, text in verdicts)
        detail += (f"; p99 base {ms(old['p99'])} new {ms(cur['p99'])}; max base {ms(old['max'])} "
                   f"new {ms(cur['max'])} (report only)")
        worst = "FAIL" if any(v == "FAIL" for _, v, _ in verdicts) else (
            "NO BASELINE" if any(v == "NO BASELINE" for _, v, _ in verdicts) else "pass")
        rows.append((name, worst, detail))
    return rows


def jitter_row(base, new, args) -> tuple[str, str, str]:
    old, cur = base["figures"].get("motion_reaction"), new["figures"].get("motion_reaction")
    if old is None or cur is None:
        return ("motion_jitter", "MISSING", "motion_reaction missing on one side")
    if None in (old["p50"], old["p95"]):
        return ("motion_jitter", "NO BASELINE", "base percentiles fall on failed attempts")
    if None in (cur["p50"], cur["p95"]):
        return ("motion_jitter", "FAIL", "new percentiles fall on failed attempts")
    j_old, j_new = old["p95"] - old["p50"], cur["p95"] - cur["p50"]
    limit = j_old + max(args.rel_jitter * j_old, args.abs_jitter_ms * 1e6)
    tail = lambda f: None if f["p99"] is None else f["p99"] - f["p50"]  # noqa: E731
    return ("motion_jitter", "FAIL" if j_new > limit else "pass",
            f"p95-p50 base {ms(j_old)} new {ms(j_new)} limit {ms(limit)} ms; "
            f"p99-p50 base {ms(tail(old))} new {ms(tail(cur))} (report only)")


def e6_row(new, args) -> tuple[str, str, str]:
    row = new["figures"].get("edge_to_node_e6")
    if row is None:
        return ("edge_to_node_e6", "MISSING", "no History node-attempt figure in the new results")
    limit = args.e6_p99_ms * 1e6
    if row["p99"] is None:
        return ("edge_to_node_e6", "FAIL", f"p99 falls on a failed attempt "
                                           f"(failed {row['failed']} of {row['attempts']})")
    return ("edge_to_node_e6", "FAIL" if row["p99"] > limit else "pass",
            f"p50 {ms(row['p50'])} p99 {ms(row['p99'])} max {ms(row['max'])} limit p99 "
            f"{ms(limit)} ms (absolute, n {row['n']})")


def engine_rows(engine, args) -> list[tuple[str, str, str]]:
    alone = engine["figures"].get("engine.alone")
    if alone is None:
        return [("engine", "MISSING", "no engine.alone figure")]
    rows = []
    for name in ENGINE_LOADED:
        row = engine["figures"].get(name)
        if row is None:
            rows.append((name, "MISSING", ""))
            continue
        limit = alone["p99"] + args.engine_abs_ms * 1e6
        rows.append((name, "FAIL" if row["p99"] > limit else "pass",
                     f"p50 {row['p50'] / 1e3:.1f} us p99 {row['p99'] / 1e3:.1f} us; alone p99 "
                     f"{alone['p99'] / 1e3:.1f} us; limit {limit / 1e3:.1f} us"))
    return rows


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--base", type=Path, action="append", required=True)
    parser.add_argument("--new", type=Path, action="append", required=True)
    parser.add_argument("--aa", type=Path, action="append")
    parser.add_argument("--engine", type=Path)
    parser.add_argument("--rel-p50", type=float, default=0.10)
    parser.add_argument("--abs-p50-ms", type=float, default=2.0)
    parser.add_argument("--rel-p95", type=float, default=0.15)
    parser.add_argument("--abs-p95-ms", type=float, default=5.0)
    parser.add_argument("--rel-jitter", type=float, default=0.25)
    parser.add_argument("--abs-jitter-ms", type=float, default=5.0)
    parser.add_argument("--e6-p99-ms", type=float, default=10.0)
    parser.add_argument("--engine-abs-ms", type=float, default=1.0)
    args = parser.parse_args()
    try:
        base, new = merged(args.base), merged(args.new)
        aa = merged(args.aa) if args.aa else None
        engine = latency_results.load(args.engine) if args.engine else None
    except (OSError, ValueError, KeyError) as error:
        print(f"unusable input: {error}", file=sys.stderr)
        return 2
    others = [new] + ([aa] if aa else [])
    for other in others:
        for key in ("machine", "condition"):
            if other[key] != base[key]:
                print(f"refusing: {key} differs ({base[key]!r} vs {other[key]!r}); a budget compares "
                      "one machine under one condition (OD-240)", file=sys.stderr)
                return 2
    if engine is not None and engine["machine"] != base["machine"]:
        print(f"refusing: the engine figures are from {engine['machine']!r}, not {base['machine']!r}",
              file=sys.stderr)
        return 2
    print(f"machine {base['machine']}, condition {base['condition']}")
    print(f"base {base['release']} at {base['commit']}; new {new['release']} at {new['commit']}"
          + (f"; A/A {aa['commit']}" if aa else ""))
    rows = relative_rows(base, new, aa, args) + [jitter_row(base, new, args), e6_row(new, args)]
    if engine is not None:
        rows += engine_rows(engine, args)
    for name, verdict, detail in rows:
        print(f"{verdict:12} {name:28} {detail}")
    failed = [name for name, verdict, _ in rows if verdict == "FAIL"]
    open_rows = [name for name, verdict, _ in rows if verdict not in ("FAIL", "pass")]
    if failed:
        print("RESULT: FAIL (" + ", ".join(failed) + ")")
        return 1
    if open_rows:
        print("RESULT: INCOMPLETE (" + ", ".join(open_rows) + ")")
        return 3
    print("RESULT: pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
