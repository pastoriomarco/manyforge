#!/usr/bin/env python3
"""Join qualification timing CSVs from one host process and logical-scene phase.

Use the same monotonic clock and scene lineage for all inputs. Slot zero is
the baseline and is joined by participant. The export only proves observed
checks; a participant with no recorded check has no measured latency.
"""

from __future__ import annotations

import argparse
from bisect import bisect_left, bisect_right
from collections import defaultdict
import csv
from dataclasses import dataclass
import json
from pathlib import Path
import re


@dataclass(frozen=True)
class Event:
    name: str
    ns: int
    fields: tuple[int, int, int, int]
    source: str


def read_events(paths: list[Path]) -> dict[str, list[Event]]:
    events: dict[str, list[Event]] = defaultdict(list)
    for path in paths:
        with path.open(newline="", encoding="utf-8") as file:
            rows = csv.reader(file, strict=True)
            if next(rows, None) != ["event", "ns", "a", "b", "c", "d"]:
                raise ValueError(f"{path}: expected CSV header event,ns,a,b,c,d")
            for row in rows:
                source = f"{path}:{rows.line_num}"
                if len(row) != 6 or not row[0] or any(
                    not re.fullmatch(r"[0-9]+", value) for value in row[1:]
                ):
                    raise ValueError(f"{source}: expected an event and five unsigned decimals")
                ns, a, b, c, d = map(int, row[1:])
                if max(ns, a, b, c, d) >= 1 << 64:
                    raise ValueError(f"{source}: value exceeds uint64")
                events[row[0]].append(Event(row[0], ns, (a, b, c, d), source))
    for rows in events.values():
        rows.sort(key=lambda event: event.ns)
    return events


def by_key(rows, key):
    groups = defaultdict(list)
    for row in rows:
        groups[key(row)].append(row)
    return groups


def stamps(rows, start_name, end_name, key, issues):
    """Match repeated observations only where each exact identity alternates."""
    groups = by_key(rows.get(start_name, []) + rows.get(end_name, []), key)
    pairs = []
    for identity, events in groups.items():
        events.sort(key=lambda event: (event.ns, event.name != start_name))
        pending = []
        for event in events:
            if event.name == start_name:
                pending.append(event)
            elif len(pending) == 1:
                pairs.append((pending[0], event))
                pending.clear()
            else:
                issues.append({
                    "status": "ambiguous" if pending else "missing",
                    "events": [start_name, end_name],
                    "identity": identity,
                    "sources": [row.source for row in pending] + [event.source],
                })
                pending.clear()
        if pending:
            issues.append({
                "status": "ambiguous" if len(pending) > 1 else "missing",
                "events": [start_name, end_name],
                "identity": identity,
                "sources": [row.source for row in pending],
            })
    return sorted(pairs, key=lambda pair: pair[0].ns)


def distribution(values):
    ordered = sorted(values)
    count = len(ordered)
    summary = {"count": count}
    if count:
        for percentile in (50, 95, 99, 100):
            index = (count * percentile + 99) // 100 - 1
            summary["max" if percentile == 100 else f"p{percentile}"] = ordered[index]
    return summary


STOP_EVENTS = {
    "StopT0", "StopT3", "StopWithdraw", "StopFence", "StopSpec", "StopPlanEnter",
    "StopPlanLeave", "StopClientStart", "StopClientWorker", "StopClientCancel",
    "StopClientReply", "StopClientEnd",
}
STOP_KINDS = {1: "moving", 2: "spring", 3: "cold"}


def one(rows, name, issues, *, required):
    if len(rows) == 1:
        return rows[0]
    if rows or required:
        issues.append({
            "status": "ambiguous" if rows else "missing",
            "event": name,
            "sources": [row.source for row in rows],
        })
    return None


def elapsed(start, end, metric, issues):
    if start is None or end is None:
        return None
    if end < start:
        issues.append({"status": "inconsistent", "metric": metric, "start_ns": start, "end_ns": end})
        return None
    return end - start


def stop_trials(events, issues):
    per_trace = {
        name: by_key(events.get(name, []), lambda event: event.fields[0])
        for name in STOP_EVENTS
    }
    per_request = {
        name: by_key(events.get(name, []), lambda event: event.fields[:2])
        for name in ("StopClientWorker", "StopClientCancel", "StopClientReply", "StopClientEnd")
    }
    planner_calls = by_key(
        stamps({name: [row for row in events.get(name, []) if row.fields[0]]
                for name in ("StopPlanEnter", "StopPlanLeave")},
               "StopPlanEnter", "StopPlanLeave", lambda event: event.fields, issues),
        lambda call: call[0].fields[0],
    )

    def client_attempt(start, trial_issues, *, withdrawn):
        _, client, request, request_started_ns = start.fields
        identity = (client, request)
        matched = {
            name: one(groups.get(identity, []), name, trial_issues,
                      required=name != "StopClientCancel" or withdrawn)
            for name, groups in per_request.items()
        }
        worker, cancel, reply, end = matched.values()
        if reply and (reply.fields[3] != 1 or (withdrawn and reply.fields[2] != 1)):
            trial_issues.append({
                "status": "unmeasured", "event": "StopClientReply",
                "reason": "frame did not witness the requested reply", "source": reply.source,
            })
        return {
            "client": client, "request": request,
            "request_started_ns": request_started_ns,
            "worker_generation": worker.fields[2] if worker else None,
            "worker_pid": worker.fields[3] if worker else None,
            "cancel_ns": cancel.ns if cancel else None,
            "reply_ns": reply.ns if reply and reply.fields[3] == 1 and
            (not withdrawn or reply.fields[2] == 1) else None,
            "frame_return_ns": reply.ns if reply else None,
            "cancelled_at_frame": reply.fields[2] if reply else None,
            "matched_response_type": reply.fields[3] if reply else None,
            "cancelled": end.fields[2] if end else None,
            "outcome": end.fields[3] if end else None,
        }

    speculative_traces = set(per_trace["StopSpec"]) | set(per_trace["StopFence"])
    traces = {
        trace
        for name in ("StopT0", "StopT3", "StopWithdraw", "StopPlanEnter", "StopPlanLeave")
        for trace in per_trace[name]
        if trace and trace not in speculative_traces
    }
    if not traces:
        issues.append({"status": "missing", "event": "StopT0"})
    trials = []
    for trace in sorted(traces):
        trial_issues = []
        t0 = one(per_trace["StopT0"].get(trace, []), "StopT0", trial_issues, required=True)
        t3 = one(per_trace["StopT3"].get(trace, []), "StopT3", trial_issues, required=True)
        calls = planner_calls.get(trace, [])
        skipped = t3.fields[2] if t3 else None
        withdrawal = one(per_trace["StopWithdraw"].get(trace, []), "StopWithdraw",
                         trial_issues, required=skipped == 0)
        speculative = {}
        if skipped:
            trial_issues.append({"status": "skipped", "phase": "withdrawal"})
        elif withdrawal:
            _, spec_trace, worker_active, _ = withdrawal.fields
            if spec_trace and worker_active:
                starts = per_trace["StopClientStart"].get(spec_trace, [])
                if len(starts) > 1:
                    starts = [
                        start for start in starts if start.ns <= withdrawal.ns and
                        not any(end.ns < withdrawal.ns for end in per_request["StopClientEnd"].get(
                            start.fields[1:3], []
                        ))
                    ]
                start = one(starts,
                            "speculative StopClientStart", trial_issues, required=True)
                if start:
                    speculative = client_attempt(start, trial_issues, withdrawn=True)
            else:
                trial_issues.append({"status": "unmeasured", "phase": "cancellation",
                                     "reason": "no active speculative client request witnessed"})
        plans = []
        if calls:
            starts = per_trace["StopClientStart"].get(trace, [])
            if not starts:
                trial_issues.append({"status": "missing", "event": "StopClientStart"})
            for start in starts:
                # The trace establishes ownership. The call window distinguishes
                # sequential planner calls within the same trace.
                matched_calls = [
                    enter for enter, leave in calls if enter.ns <= start.ns <= leave.ns
                ]
                enter = one(matched_calls, "enclosing StopPlanEnter", trial_issues, required=True)
                plan = client_attempt(start, trial_issues, withdrawn=False)
                plan["operation"] = enter.fields[2] if enter else None
                plan["attempt"] = enter.fields[3] if enter else None
                if enter is None:
                    plan["reply_ns"] = None
                    plan["request_started_ns"] = None
                plans.append(plan)
            for plan in plans:
                plan["durations_ns"] = {
                    "t4_minus_t0": elapsed(t0.ns if t0 else None, plan["request_started_ns"],
                                           "t4_minus_t0", trial_issues),
                    "t5_minus_t4": elapsed(plan["request_started_ns"], plan["reply_ns"],
                                           "t5_minus_t4", trial_issues),
                }
        elif not per_trace["StopPlanEnter"].get(trace):
            trial_issues.append({"status": "unmeasured", "phase": "stop_plan",
                                 "reason": "no Stop planner entry witnessed"})
        # A multi-request plan keeps each request's T4/T5 separately.
        plan = plans[0] if len(plans) == 1 else {}
        t1 = speculative.get("cancel_ns")
        t2 = speculative.get("reply_ns")
        t4 = plan.get("request_started_ns")
        t5 = plan.get("reply_ns")
        timestamps = {
            "t0": t0.ns if t0 else None, "t1": t1, "t2": t2,
            "t3": t3.ns if t3 else None, "t4": t4, "t5": t5,
        }
        if t0 and t3 and t0.fields[1] != t3.fields[1]:
            trial_issues.append({"status": "inconsistent", "reason": "kernel mismatch in withdrawal"})
        stages = {"t2_minus_t1": ("t1", "t2"), "t3_minus_t0": ("t0", "t3"),
                  "t4_minus_t0": ("t0", "t4"), "t5_minus_t4": ("t4", "t5")}
        durations = {
            name: elapsed(timestamps[start], timestamps[end], name, trial_issues)
            for name, (start, end) in stages.items()
        }
        if skipped:
            durations["t3_minus_t0"] = None
        trials.append({
            "trace": trace, "kind": STOP_KINDS.get(t0.fields[2]) if t0 else None,
            "kernel": t0.fields[1] if t0 else None,
            "source_execution": t0.fields[3] if t0 and t0.fields[2] != 3 else None,
            "cold_candidate": t0.fields[3] if t0 and t0.fields[2] == 3 else None,
            "planner_calls": [
                {"operation": enter.fields[2], "attempt": enter.fields[3],
                 "entered_ns": enter.ns, "left_ns": leave.ns}
                for enter, leave in calls
            ],
            "speculative": speculative, "plan_requests": plans,
            "withdrawal": withdrawal.fields[1:] if withdrawal else None,
            "timestamps_ns": timestamps, "durations_ns": durations,
            "issues": trial_issues,
        })
    fences = []
    for row in sorted(events.get("StopFence", []) + events.get("StopSpec", []),
                      key=lambda event: event.ns):
        trace, kernel, preparation, predecessor = row.fields
        evidence = []
        requests = []
        if row.name == "StopFence":
            starts = per_trace["StopClientStart"].get(trace, [])
            requests = [client_attempt(start, evidence, withdrawn=True) for start in starts]
            if not requests:
                evidence.append({"status": "unmeasured", "reason": "no client request witnessed"})
        fences.append({"event": row.name, "spec_trace": trace, "kernel": kernel,
                       "preparation": preparation, "predecessor": predecessor,
                       "ns": row.ns, "source": row.source,
                       "client_requests": requests, "issues": evidence})
    return trials, fences


SCENE_EVENTS = {
    "SceneLockWait", "SceneLockAcquired", "SceneCommit", "SceneBuildStart",
    "SceneBuildEnd", "SlotResolveStart", "SlotPublish", "CheckStart", "CheckEnd",
}


def scene_measurements(events, issues):
    locks = stamps(events, "SceneLockWait", "SceneLockAcquired", lambda row: row.fields, issues)
    builds = stamps(events, "SceneBuildStart", "SceneBuildEnd", lambda row: row.fields[:2], issues)
    slots = stamps(events, "SlotResolveStart", "SlotPublish",
                   lambda row: (row.fields[0], *row.fields[2:]), issues)
    checks = stamps(events, "CheckStart", "CheckEnd", lambda row: row.fields, issues)
    commits = events.get("SceneCommit", [])
    for event_name in ("SceneCommit", "SceneBuildStart", "CheckStart"):
        if not events.get(event_name):
            issues.append({"status": "missing", "event": event_name})

    build_ends = events.get("SceneBuildEnd", [])
    worlds = by_key((row for row in build_ends if row.fields[2] and row.fields[3] == 1),
                    lambda row: (row.fields[2], row.fields[1]))
    publications = by_key(events.get("SlotPublish", []), lambda row: row.fields[0])
    observations = defaultdict(list)
    check_rows = []
    for start, end in checks:
        slot, world, revision, participant = start.fields
        possible = [
            row for row in worlds.get((world, revision), []) if row.ns <= start.ns
        ]
        check = {"slot": slot, "world": world, "revision": revision, "participant": participant,
                 "start_ns": start.ns, "duration_ns": end.ns - start.ns}
        check_rows.append(check)
        if len(possible) != 1:
            check["status"] = "ambiguous" if possible else "no_recorded_build"
            continue
        built = possible[0]
        publisher = built.fields[0]
        check["publisher"] = publisher
        check["status"] = "observed"
        if slot:
            prior = publications[slot]
            i = bisect_right(prior, start.ns, key=lambda row: row.ns) - 1
            if i >= 0 and prior[i].fields[2:] == (world, revision):
                check["publication_age_ns"] = start.ns - prior[i].ns
            else:
                check["publication_age_status"] = "no_matching_prior_publication"
        else:
            check["publication_age_ns"] = start.ns - built.ns
        observations[(publisher, slot, participant)].append((start.ns, revision))

    outcomes = by_key(build_ends, lambda row: row.fields[:2])
    commit_rows = []
    for commit in commits:
        publisher, transaction, revision, prior_revision = commit.fields
        witness_rows = []
        for (owner, slot, participant), observed in observations.items():
            if owner != publisher:
                continue
            first = bisect_left(observed, commit.ns, key=lambda check: check[0])
            eligible = next((observed[i] for i in range(first, len(observed))
                             if observed[i][1] >= revision), None)
            witness = {"slot": slot, "participant": participant}
            if eligible is None:
                witness["status"] = "no_later_check_witnessed"
            else:
                ns, rev = eligible
                witness.update({"status": "exact" if rev == revision else "superseded",
                                "checked_revision": rev, "check_ns": ns, "latency_ns": ns - commit.ns})
            witness_rows.append(witness)
        commit_rows.append({
            "publisher": publisher, "transaction": transaction,
            "revision": revision, "prior_revision": prior_revision, "ns": commit.ns,
            "build_outcomes": [row.fields[3] for row in outcomes.get((publisher, revision), [])],
            "checks": witness_rows,
            "status": "checked" if any("latency_ns" in row for row in witness_rows)
            else "no_check_witnessed",
        })

    return {
        "commits": commit_rows,
        "checks": check_rows,
        "locks": [{"identity": start.fields, "ns": start.ns, "duration_ns": end.ns - start.ns}
                  for start, end in locks],
        "builds": [
            {"publisher": start.fields[0], "revision": start.fields[1],
             "change": start.fields[2], "on_builder": start.fields[3],
             "start_ns": start.ns, "end_ns": end.ns, "world": end.fields[2],
             "outcome": {1: "completed", 2: "failed", 3: "superseded"}.get(end.fields[3], "unknown"),
             "duration_ns": end.ns - start.ns}
            for start, end in builds
        ],
        "slot_resolution": [
            {"slot": start.fields[0], "world": start.fields[2], "revision": start.fields[3],
             "bundle": end.fields[1], "publication_ns": end.ns, "duration_ns": end.ns - start.ns}
            for start, end in slots
        ],
    }


def stop_handovers(events, issues):
    rows = events.get("StopHandover", [])
    if not rows:
        issues.append({"status": "unmeasured", "event": "StopHandover",
                       "reason": "no lane visits witnessed"})

    observations = []
    for (stop, operation), visits in sorted(by_key(rows, lambda row: row.fields[:2]).items()):
        first = visits[0]
        blocked = first.fields[2] != 0
        clear = next((visit for visit in visits if visit.fields[2] == 0), None)
        observation = {
            "stop": stop,
            "b_operation": operation,
            "stratum": "blocked" if blocked else "unblocked",
            "acceptance_to_lane_ns": first.fields[3],
            "acceptance_to_progress_ns": clear.fields[3] if clear else None,
            "observed_deferral_ns": clear.ns - first.ns if blocked and clear else None,
            "visits": [
                {"ns": visit.ns, "source_execution": visit.fields[2],
                 "kernel_elapsed_ns": visit.fields[3], "source": visit.source}
                for visit in visits
            ],
        }
        sources = {visit.fields[2] for visit in visits if visit.fields[2]}
        if (not stop or not operation or len(sources) > 1
                or any(right.fields[3] < left.fields[3]
                       or (right.ns == left.ns and right.fields != left.fields)
                       for left, right in zip(visits, visits[1:]))
                or (clear and any(visit.ns > clear.ns and visit.fields[2] for visit in visits))):
            observation.update(
                status="ambiguous", acceptance_to_lane_ns=None,
                acceptance_to_progress_ns=None, observed_deferral_ns=None,
            )
        elif clear is None:
            observation["status"] = "missing_clear"
        else:
            observation["status"] = "observed"
        observations.append(observation)

    summaries = {}
    for stratum in ("blocked", "unblocked"):
        samples = [row for row in observations if row["stratum"] == stratum]
        summaries[stratum] = {
            "observations": len(samples),
            "observed": sum(row["status"] == "observed" for row in samples),
            "missing_clear": sum(row["status"] == "missing_clear" for row in samples),
            "ambiguous": sum(row["status"] == "ambiguous" for row in samples),
            **{
                field: distribution(row[field] for row in samples if row[field] is not None)
                for field in ("observed_deferral_ns", "acceptance_to_lane_ns", "acceptance_to_progress_ns")
            },
        }
    if not any(row["status"] == "observed" and row["stratum"] == "blocked" for row in observations):
        issues.append({"status": "unmeasured", "event": "StopHandover",
                       "reason": "no complete blocked observation"})
    return observations, summaries


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=Path, nargs="+", help="CSV exports from one host process run")
    parser.add_argument("--scope", choices=("all", "stop", "scene", "handover"), default="all")
    args = parser.parse_args()
    try:
        events = read_events(args.csv)
    except (OSError, ValueError, csv.Error) as error:
        parser.error(str(error))

    issues = [
        {"status": "overflow", "lost": row.fields[0], "source": row.source}
        for row in events.get("Overflow", [])
    ]
    for name in sorted(events.keys() - STOP_EVENTS - SCENE_EVENTS - {"Overflow", "StopHandover"}):
        issues.append({"status": "unknown_event", "event": name, "count": len(events[name])})
    report = {"scope": args.scope, "overflow_free": "Overflow" not in events, "issues": issues}
    summaries = {}
    if args.scope in ("all", "stop"):
        trials, fences = stop_trials(events, issues)
        report.update(stop_trials=trials, speculative_events=fences)
        timings = defaultdict(lambda: defaultdict(list))
        for trial in trials:
            samples = timings[trial["kind"] or "unknown"]
            for name, value in trial["durations_ns"].items():
                if value is not None:
                    samples[name].append(value)
            if len(trial["plan_requests"]) > 1:
                for plan in trial["plan_requests"]:
                    for name, value in plan["durations_ns"].items():
                        if value is not None:
                            samples[name].append(value)
        summaries["stop_by_kind"] = {
            kind: {name: distribution(values) for name, values in sorted(samples.items())}
            for kind, samples in sorted(timings.items())
        }
    if args.scope in ("all", "scene"):
        scene = scene_measurements(events, issues)
        report["scene"] = scene
        summaries.update(
            {name + "_ns": distribution(row["duration_ns"] for row in scene[name])
             for name in ("checks", "locks", "builds", "slot_resolution")}
        )
        summaries["commit_to_check_ns"] = distribution(
            check["latency_ns"] for commit in scene["commits"] for check in commit["checks"]
            if "latency_ns" in check
        )
        summaries["publication_age_ns"] = distribution(
            row["publication_age_ns"] for row in scene["checks"] if "publication_age_ns" in row
        )
    if args.scope == "handover" or (args.scope == "all" and "StopHandover" in events):
        report["stop_handover"], summaries["stop_handover"] = stop_handovers(events, issues)
    # Retain diagnostic rows on overflow but keep truncated captures out of summaries.
    report["summary_ns"] = summaries if report["overflow_free"] else None
    print(json.dumps(report, indent=2))
    return 0 if report["overflow_free"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
