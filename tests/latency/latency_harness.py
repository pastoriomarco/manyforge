#!/usr/bin/env python3
"""Latency suite harness (OD-441, plan S2.8 and SA.2).

Runs inside the rig container (the release's own workbench container, Mock
lane) beside the product, never inside it, and measures 0.3.1 and 0.4.0 the
same way, at public boundaries only. No product file, probe or setting is
added: the product runs exactly as released, so measuring cannot slow its
execution path. Every instant is CLOCK_MONOTONIC (the harness, the recorder,
the execution host and the engine share it).

  entry    just before the timed request is written on an already-connected
           socket (time.monotonic_ns)
  arrival  RMW reception instant, at the test-side recorder, of the effect on
           the stock controller's public action status or speed-scaling
           topic (arrival_recorder.cpp)

Figures (Scenarios: latency_scenarios.py):
  edge_reaction        Mock input edge (station_io.edge_sensor) -> the gripper
                       goal of the node after the wait accepted at the
                       controller. Both edges are samples.
  edge_to_node_e6      0.4.0 only: the same entry -> the waiting node's
                       attempt end in the engine (History
                       program_node_attempt_finished, stamped finished_at_ns).
                       Includes the Mock input's HTTP ingress, so it is an
                       upper bound of E6's "edge to node reaction".
  motion_reaction      Mock input edge -> the next motion's goal accepted at
                       the controller, beside four background loops in the
                       same run. motion_jitter is derived from it
                       (compare_latency.py: p95 - p50, p99 - p50).
  chain_first_request  Mock input edge -> the gripper goal of a branch whose
                       sibling, first in child order, runs 50 instant nodes
                       on the same edge (D37). Rising edges are samples.
  stop                 operator Program Stop (`program_motion_stop`, control
                       exchange) -> the first effect on the moving arm goal
                       (CANCELING/CANCELED/ABORTED, or a stop/hold goal
                       accepted). stop_ingress: entry -> the receipt's
                       received_monotonic_ns (report only).
  scale                `runtime_scale` -> the first changed
                       speed_scaling_input (C.3, MS-9).

Outcomes of every attempt (samples.jsonl): accepted (a latency), refused
(HTTP 4xx, receipt rejected, ok=false), unknown (5xx, transport), no_arrival
(no effect within ARRIVAL_TIMEOUT_S), goal_ended (Stop: the target goal
succeeded and the Program moved on), natural_completion (Stop: the product let
the goal finish; no sample), warmup, setup_failed (no request sent). refused,
unknown, no_arrival and goal_ended rank as +inf (latency_results.py).

A path that cannot be set up five times in a row is aborted and recorded; the
other paths continue. The harness never retries a timed request.
"""

from __future__ import annotations

import argparse
import json
import multiprocessing
import os
import platform
import random
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any, Callable

sys.path.insert(0, str(Path(__file__).resolve().parent))
import latency_results  # noqa: E402
import release_api  # noqa: E402

GOAL_ACCEPTED, GOAL_EXECUTING, GOAL_CANCELING = 1, 2, 3
GOAL_SUCCEEDED, GOAL_CANCELED, GOAL_ABORTED = 4, 5, 6
TERMINAL = (GOAL_SUCCEEDED, GOAL_CANCELED, GOAL_ABORTED)
ARM, GRIPPER = "follow_joint_trajectory", "gripper_cmd"
EDGE_SIGNAL = {"component_id": "station_io", "signal_name": "edge_sensor"}
ARRIVAL_TIMEOUT_S = 5.0
SETTLE_TIMEOUT_S = 30.0
# After the previous reaction ended: long enough for the Program's next wait
# to be registered (the result travels back through the host first), random
# so no sample is locked to a period of either release.
EDGE_PAUSE_S = (0.25, 0.5)
# Stop fires 0.2-0.8 s into a move of the latency_stop Scenario (moves of
# several seconds), so it always lands mid-motion.
STOP_FIRE_S = (0.2, 0.8)
MIN_MOVE_S = 2.5
NATURAL_COMPLETION_QUIET_NS = 1_000_000_000
MAX_CONSECUTIVE_FAILURES = 5
RECORDER_LOG_CAP_BYTES = 50 * 1024 * 1024
FAILED = ("refused", "unknown", "no_arrival", "goal_ended")
PATHS = ("edge_reaction", "motion_reaction", "chain_first_request", "stop", "scale")


def mono() -> int:
    return time.monotonic_ns()


def describe(error: BaseException) -> str:
    info = getattr(error, "info", None)
    return repr(error) + ("" if info is None else " " + json.dumps(info, default=str)[:1500])


class SampleError(Exception):
    """A sample could not be set up; recorded as setup_failed."""


# ------------------------------------------------------------------ recorder

class Recorder:
    """arrival_recorder subprocess; arrivals kept in memory for lookups."""

    def __init__(self, binary: Path, cpu: int | None, fifo: int, raw_log: Path) -> None:
        argv = [str(binary)] + (["--fifo", str(fifo)] if fifo > 0 else []) + \
            (["--cpu", str(cpu)] if cpu is not None else [])
        self.proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     text=True, bufsize=1)
        self.lock = threading.Condition()
        self.status: list[tuple[int, str, str, int]] = []   # recv, topic, goal, status
        self.scale: list[tuple[int, float]] = []
        self.goal_state: dict[tuple[str, str], int] = {}
        self.first_seen: dict[tuple[str, str], int] = {}
        self.first_exec: dict[tuple[str, str], int] = {}
        self.ended_at: dict[tuple[str, str], int] = {}
        self.rig: list[str] = []
        self.dead: str | None = None
        self.raw = raw_log.open("w")
        self.raw_bytes = 0
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self) -> None:
        assert self.proc.stdout is not None
        try:
            for line in self.proc.stdout:
                if self.raw_bytes + len(line) <= RECORDER_LOG_CAP_BYTES:
                    self.raw.write(line)
                    self.raw_bytes += len(line)
                f = line.split()
                if not f:
                    continue
                with self.lock:
                    if f[0] == "STATUS":
                        recv, key, state = int(f[1]), (f[3], f[4]), int(f[5])
                        self.status.append((recv, key[0], key[1], state))
                        self.goal_state[key] = state
                        self.first_seen.setdefault(key, recv)
                        if state == GOAL_EXECUTING:
                            self.first_exec.setdefault(key, recv)
                        if state in TERMINAL:
                            self.ended_at.setdefault(key, recv)
                    elif f[0] == "SCALE":
                        self.scale.append((int(f[1]), float(f[4])))
                    elif f[0] == "RIG":
                        self.rig.append(" ".join(f[1:]))
                    self.lock.notify_all()
            reason = f"recorder exited with {self.proc.wait()}"
        except Exception as error:  # the reader must never end silently
            reason = f"recorder reader failed: {error!r}"
        with self.lock:
            self.dead = reason
            self.lock.notify_all()

    def wait_for(self, predicate: Callable[[], Any], timeout_s: float):
        deadline = time.monotonic() + timeout_s
        with self.lock:
            while True:
                if self.dead:
                    raise RuntimeError(self.dead)
                hit = predicate()
                if hit is not None:
                    return hit
                left = deadline - time.monotonic()
                if left <= 0:
                    return None
                self.lock.wait(left)

    # Call the helpers below with the lock held (from wait_for).
    def new_goal(self, kind: str, after: int) -> tuple[int, tuple[str, str]] | None:
        """(reception, goal) of the first goal of this action kind first seen
        at or after `after`."""
        hits = [(at, key) for key, at in self.first_seen.items() if kind in key[0] and at >= after]
        return min(hits) if hits else None

    def executing(self, kind: str, since: int) -> tuple[str, str] | None:
        for key, state in self.goal_state.items():
            if kind in key[0] and state == GOAL_EXECUTING and self.first_exec.get(key, 0) >= since:
                return key
        return None

    def idle(self, kind: str, since: int) -> bool | None:
        return True if not any(kind in k[0] and s not in TERMINAL and self.first_seen[k] >= since
                               for k, s in self.goal_state.items()) else None

    def first_effect(self, goal: tuple[str, str], after: int):
        """('effect', recv) of a Stop's first controller-side effect on the
        target goal after `after`; ('goal_ended', recv) when the goal
        succeeded and the Program started another one (the Stop did not act);
        ('natural_completion', recv) when it succeeded and nothing followed
        for 1 s (the product let it finish); else None."""
        topic, target = goal
        succeeded = None
        for recv, t, g, s in self.status:
            if t != topic:
                continue
            if g == target and s == GOAL_SUCCEEDED:
                succeeded = recv
                continue
            if recv < after:
                continue
            if succeeded is not None and g != target and s in (GOAL_ACCEPTED, GOAL_EXECUTING):
                return ("goal_ended", succeeded)
            if g == target and s in (GOAL_CANCELING, GOAL_CANCELED, GOAL_ABORTED):
                return ("effect", recv)
            if g != target and s in (GOAL_ACCEPTED, GOAL_EXECUTING):
                return ("effect", recv)
        if succeeded is not None and mono() - succeeded > NATURAL_COMPLETION_QUIET_NS:
            return ("natural_completion", succeeded)
        return None

    def close(self) -> None:
        try:
            assert self.proc.stdin is not None
            self.proc.stdin.write("QUIT\n")
            self.proc.stdin.flush()
            self.proc.wait(10)
        except Exception:
            self.proc.kill()
        self.raw.close()


# ------------------------------------------------------------- timed request

class TimedClient:
    """A fresh, already-connected socket per sample, so neither a TCP connect
    nor a server-closed keep-alive connection falls inside the timed window."""

    def __init__(self, base: str) -> None:
        host, port = base.removeprefix("http://").split(":")
        self.host, self.port = host, int(port)

    def post(self, path: str, body: dict[str, Any]) -> tuple[int, int, int, Any]:
        """(entry, answered, HTTP status or -1, payload)."""
        data = json.dumps(body).encode()
        request = (f"POST {path} HTTP/1.1\r\nHost: {self.host}:{self.port}\r\n"
                   "Content-Type: application/json\r\nAccept: application/json\r\n"
                   f"Content-Length: {len(data)}\r\nConnection: close\r\n\r\n").encode() + data
        sock = socket.create_connection((self.host, self.port), timeout=30)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        entry = mono()
        try:
            sock.sendall(request)
            chunks = []
            while chunk := sock.recv(65536):
                chunks.append(chunk)
        except OSError as error:
            return entry, mono(), -1, {"transport_error": repr(error)}
        finally:
            sock.close()
        answered = mono()
        raw = b"".join(chunks)
        head_end = raw.find(b"\r\n\r\n")
        try:
            status = int(raw.split(b" ", 2)[1])
        except (IndexError, ValueError):
            return entry, answered, -1, {"transport_error": "malformed response"}
        body_bytes = raw[head_end + 4:] if head_end >= 0 else b""
        if b"transfer-encoding: chunked" in raw[:head_end].lower():
            body_bytes = _dechunk(body_bytes)
        try:
            payload = json.loads(body_bytes) if body_bytes else {}
        except ValueError:
            payload = {"raw": body_bytes[:500].decode(errors="replace")}
        return entry, answered, status, payload


def _dechunk(data: bytes) -> bytes:
    out, i = bytearray(), 0
    while i < len(data):
        j = data.find(b"\r\n", i)
        size = int(data[i:j].split(b";")[0], 16)
        if size == 0:
            break
        out += data[j + 2:j + 2 + size]
        i = j + 2 + size + 2
    return bytes(out)


def classify_response(status: int, payload: Any) -> tuple[str, int | None, Any]:
    """(outcome, the receipt's received_monotonic_ns or None, error)."""
    if status == -1 or status >= 500:
        return "unknown", None, payload
    if status >= 400:
        return "refused", None, payload
    receipt = payload.get("receipt") if isinstance(payload, dict) else None
    result = payload.get("result", payload) if isinstance(payload, dict) else payload
    received = None
    if isinstance(receipt, dict):
        try:
            received = int(receipt.get("received_monotonic_ns"))
        except (TypeError, ValueError):
            received = None
        if receipt.get("disposition") not in ("received", "joined"):
            return "refused", received, {"disposition": receipt.get("disposition"),
                                         "code": receipt.get("code")}
    if isinstance(result, dict) and result.get("ok") is False:
        return "refused", received, result.get("error")
    return "accepted", received, None


# ------------------------------------------------------------------ CPU load

def _hog(cpu: int) -> None:
    os.sched_setaffinity(0, {cpu})
    while True:
        pass


def start_hogs(cpus: str) -> list[multiprocessing.Process]:
    """One busy SCHED_OTHER process per listed CPU (the cpu_ordinary condition)."""
    chosen: list[int] = []
    for part in filter(None, cpus.split(",")):
        lo, _, hi = part.partition("-")
        chosen.extend(range(int(lo), int(hi or lo) + 1))
    hogs = [multiprocessing.Process(target=_hog, args=(cpu,), daemon=True) for cpu in chosen]
    for hog in hogs:
        hog.start()
    return hogs


# ------------------------------------------------------------------- the rig

class Rig:
    def __init__(self, args: argparse.Namespace, recorder: Recorder) -> None:
        self.args = args
        self.soak = release_api.load_soak_module(args.source_root)
        self.soak.BASE = args.setup_base
        self.api = release_api.Adapter(self.soak, args.headless)
        self.client = TimedClient(args.headless)
        self.recorder = recorder
        self.samples = (args.out / "samples.jsonl").open("x")
        self.run_id: Any = None
        self.scenario: str | None = None
        self.motion_since = 0
        self.taken: dict[str, int] = {}
        self.attempts: dict[str, list[dict[str, Any]]] = {}
        self.path_since = 0
        self.notes: dict[str, str] = {}

    # -- workload -------------------------------------------------------------
    def end_run(self) -> None:
        if self.run_id is not None:
            self.api.end_run(self.run_id)
            self.run_id = None
        self.soak.reset_cycle()

    def ensure_scenario(self, scenario: str) -> None:
        if self.scenario == scenario:
            return
        self.end_run()
        self.soak.do_load(scenario)
        self.api.refresh_start_id()
        self.soak.bring_up({}, 180)
        self.scenario = scenario

    def ensure_running(self, timeout_s: float = 90) -> None:
        """A run exists and every group is running (started or resumed)."""
        deadline = time.monotonic() + timeout_s
        last: Any = None
        seen: list[Any] = []  # the last two distinct runtime-controls responses: [previous, current]
        while time.monotonic() < deadline:
            if self.run_id is None:
                self.soak.reset_cycle()
                self.run_id = self.api.start_run()
            _, run = self.soak.get(f"/api/program/runs/{self.run_id}")
            if run.get("state") not in self.soak.ACTIVE_RUN:
                last = {"state": run.get("state"), "reason_code": run.get("reason_code")}
                self.run_id = None
                continue
            status, body = self.soak.get(f"/api/program/runs/{self.run_id}/runtime-controls")
            cc = body if status == 200 else None
            groups = (cc or {}).get("execution_selections", {}).get("groups", [])
            key = self.controls_key(self.run_id, run, status, cc)
            if not seen or seen[-1][0] != key:
                seen = [*seen[-1:], (key, time.monotonic(), cc)]
            last = {"run": self.run_id, "groups": groups}
            ready = [g["group_id"] for g in groups if g.get("start_allowed") and g.get("state") == "ready"]
            if ready:
                self.soak.motion_start(self.run_id, cc, ready)
                self.motion_since = mono()
            elif any(g.get("resume_allowed") and g.get("state") == "held" for g in groups):
                self.api.resume(self.run_id)
                self.motion_since = mono()
            elif groups and all(g.get("state") == "running" for g in groups):
                return
            time.sleep(0.3)
        keys = [entry[0] for entry in seen]
        (self.args.out / "last_controls.json").write_text(json.dumps(
            [{"key": k, "monotonic_s": t, "controls": c} for k, t, c in seen], default=str, indent=1))
        raise SampleError(f"the run is not running within {timeout_s} s; last seen: {last}; "
                          f"last distinct runtime-controls keys (previous, current): {keys}")

    @staticmethod
    def controls_key(run_id: Any, run: dict[str, Any], status: int, cc: Any) -> Any:
        selections = (cc or {}).get("execution_selections", {})
        return (run_id, run.get("state"), run.get("reason_code"), status, selections.get("hold_revision"),
                tuple(sorted((g.get("group_id"), g.get("state"), g.get("start_allowed"), g.get("resume_allowed"),
                              g.get("resume_unavailable_reason")) for g in selections.get("groups", []))))

    def set_edge(self, value: bool) -> tuple[int, int, int, Any]:
        route, body = self.api.mock_input(EDGE_SIGNAL, value)
        return self.client.post(route, body)

    def settle(self, kind: str) -> None:
        """No goal of this kind started on this path is active; then a random
        pause."""
        if self.recorder.wait_for(lambda: self.recorder.idle(kind, self.path_since),
                                  SETTLE_TIMEOUT_S) is None:
            raise SampleError(f"a {kind} goal is still active after {SETTLE_TIMEOUT_S} s")
        time.sleep(random.uniform(*EDGE_PAUSE_S))

    def settle_after_stop(self) -> None:
        """Wait until the Stop has finished (no group running or stopping),
        then Resume; motion after this instant counts as new motion."""
        deadline = time.monotonic() + 15
        while self.run_id is not None and time.monotonic() < deadline:
            cc = self.soak.controls(self.run_id) or {}
            states = [g.get("state") for g in cc.get("execution_selections", {}).get("groups", [])]
            if states and not {"running", "stopping"} & set(states):
                break
            time.sleep(0.1)
        self.ensure_running()

    # -- records ----------------------------------------------------------------
    def record(self, path: str, outcome: str, entry: int | None = None,
               arrival: int | None = None, warm: bool = True, **extra: Any) -> dict[str, Any]:
        """One attempt. `warm`: the path's first --warmup samples are warm-up
        (False for figures derived from samples that already had theirs)."""
        if warm and outcome == "accepted" and self.taken.get(path, 0) < self.args.warmup:
            outcome = "warmup"
        if outcome in ("accepted", "warmup") + FAILED:
            self.taken[path] = self.taken.get(path, 0) + 1
        latency = arrival - entry if outcome == "accepted" and None not in (entry, arrival) else None
        row = {"release": self.args.release, "condition": self.args.condition, "path": path,
               "outcome": outcome, "entry_ns": entry, "arrival_ns": arrival,
               "latency_ns": latency, **extra}
        self.samples.write(json.dumps(row, default=str) + "\n")
        self.samples.flush()
        self.attempts.setdefault(path, []).append(row)
        return row

    def wanted(self, path: str) -> bool:
        return self.taken.get(path, 0) < self.args.warmup + self.args.samples

    # -- edge paths ---------------------------------------------------------------
    def edge_sample(self, path: str, kind: str, value: bool, timed: bool) -> None:
        """One Mock input edge; the reaction is the first new goal of `kind`."""
        self.settle(kind)
        route, body = self.api.mock_input(EDGE_SIGNAL, value)
        entry, answered, status, payload = self.client.post(route, body)
        outcome, _, error = classify_response(status, payload)
        hit = None
        if outcome == "accepted":
            hit = self.recorder.wait_for(lambda: self.recorder.new_goal(kind, entry),
                                         ARRIVAL_TIMEOUT_S)
            if hit is None:
                outcome = "no_arrival"
        if timed:
            self.record(path, outcome, entry, hit[0] if hit else None, edge_value=value,
                        http_status=status, answered_after_ns=answered - entry, error=error)
        elif outcome != "accepted":
            raise SampleError(f"untimed edge {value} gave {outcome}: {error}")

    def edge_low(self) -> None:
        """The edge low: the Program then waits for the rising edge (a
        Program waiting for the falling one reacts first)."""
        if self.set_edge(False)[2] != 200:
            raise SampleError("the Mock input edge_sensor cannot be set")
        time.sleep(1.0)

    def edge_path(self, path: str, scenario: str, kind: str, both_edges: bool) -> None:
        self.ensure_scenario(scenario)
        self.ensure_running()
        self.path_since = mono()
        self.edge_low()
        value = True
        failures = attempts = 0
        while self.wanted(path) and attempts < 3 * (self.args.warmup + self.args.samples):
            attempts += 1
            try:
                self.edge_sample(path, kind, value, timed=value or both_edges)
                value = not value
                failures = 0
            except SampleError as error:
                failures += 1
                self.record(path, "setup_failed", error=describe(error))
                if failures >= MAX_CONSECUTIVE_FAILURES:
                    raise
                self.settle(kind)
                self.edge_low()
                value = True

    def e6_from_history(self) -> None:
        """edge_to_node_e6 (0.4.0 only): entry -> the end of the wait node
        the edge released, from History's node attempt events."""
        rows = [r for r in self.attempts.get("edge_reaction", []) if r["outcome"] == "accepted"]
        if not rows:
            return
        since = min(r["entry_ns"] for r in rows)
        time.sleep(2.0)  # the engine delivers its records in batches
        try:
            ends = {True: self.api.node_attempt_ends("edge_wait_on", since),
                    False: self.api.node_attempt_ends("edge_wait_off", since)}
        except RuntimeError as error:
            self.notes["edge_to_node_e6"] = f"History read failed: {error}"
            return
        if not ends[True] and not ends[False]:
            self.notes["edge_to_node_e6"] = ("no program_node_attempt_finished in History "
                                             "(0.3.1 records none)")
            return
        for row in rows:
            entry = row["entry_ns"]
            end = next((e for e in ends[row["edge_value"]]
                        if entry <= e <= entry + int(ARRIVAL_TIMEOUT_S * 1e9)), None)
            self.record("edge_to_node_e6", "accepted" if end is not None else "no_arrival",
                        entry, end, warm=False, edge_value=row["edge_value"])

    # -- Stop and scale --------------------------------------------------------------
    def pick_moving_goal(self) -> tuple[str, str]:
        """An arm goal of the run, fired STOP_FIRE_S into it."""
        since = self.motion_since
        goal = self.recorder.wait_for(lambda: self.recorder.executing(ARM, since), 60)
        if goal is None:
            raise SampleError("no executing arm goal within 60 s")
        with self.recorder.lock:
            started = self.recorder.first_exec[goal]
        delay = started + int(random.uniform(*STOP_FIRE_S) * 1e9) - mono()
        if delay > 0:
            time.sleep(delay / 1e9)
        return goal

    def check_long_moves(self) -> None:
        """The latency_stop moves last several seconds on this rig; Stop
        samples are only meaningful mid-motion."""
        self.ensure_running()
        since = self.motion_since
        first = self.recorder.wait_for(lambda: self.recorder.executing(ARM, since), 60)
        if first is None:
            raise SampleError("no executing arm goal within 60 s")
        ended = self.recorder.wait_for(lambda: self.recorder.ended_at.get(first), 60)
        if ended is None:
            raise SampleError("the first latency_stop move did not end within 60 s")
        with self.recorder.lock:
            duration = (ended - self.recorder.first_exec[first]) / 1e9
        if duration < MIN_MOVE_S:
            raise RuntimeError(f"latency_stop moves last {duration:.2f} s, under {MIN_MOVE_S} s")

    def stop_sample(self) -> None:
        self.ensure_running()
        goal = self.pick_moving_goal()
        route, body = self.api.motion_stop(self.run_id)
        with self.recorder.lock:
            if self.recorder.goal_state.get(goal) != GOAL_EXECUTING:
                raise SampleError("the target goal ended while the Stop was built")
        entry, _, status, payload = self.client.post(route, body)
        outcome, received, error = classify_response(status, payload)
        arrival = None
        extra: dict[str, Any] = {}
        if outcome == "accepted":
            hit = self.recorder.wait_for(lambda: self.recorder.first_effect(goal, entry),
                                         ARRIVAL_TIMEOUT_S)
            if hit is None:
                outcome = "no_arrival"
            elif hit[0] in ("goal_ended", "natural_completion"):
                outcome = hit[0]
                extra["goal_end_after_ns"] = hit[1] - entry
            else:
                arrival = hit[1]
        receipt = payload.get("receipt") if isinstance(payload, dict) else None
        row = self.record("stop", outcome, entry, arrival, http_status=status, error=error,
                    receipt_code=receipt.get("code") if isinstance(receipt, dict) else None,
                    ingress_ns=(received - entry) if received is not None else None,
                    target_goal=goal[1], **extra)
        if row["outcome"] == "accepted" and received is not None:
            self.record("stop_ingress", "accepted", entry, received, warm=False)
        self.settle_after_stop()

    def scale_sample(self) -> None:
        self.ensure_running()
        with self.recorder.lock:
            current = self.recorder.scale[-1][1] if self.recorder.scale else 1.0
        value = 0.5 if current > 0.7 else 0.9  # always a real change
        self.pick_moving_goal()
        route, body = self.api.runtime_scale(self.run_id, value)
        entry, _, status, payload = self.client.post(route, body)
        outcome, _, error = classify_response(status, payload)

        def changed() -> int | None:
            before = [f for r, f in self.recorder.scale if r < entry]
            previous = before[-1] if before else None
            return next((r for r, f in self.recorder.scale
                         if r >= entry and (previous is None or abs(f - previous) > 1e-6)), None)
        arrival = None
        if outcome == "accepted":
            arrival = self.recorder.wait_for(changed, ARRIVAL_TIMEOUT_S)
            if arrival is None:
                outcome = "no_arrival"
        self.record("scale", outcome, entry, arrival, http_status=status, error=error, scale=value)
        # The product ramps towards the request: wait until the latest recorded
        # value is the requested one (an older equal value in the history does
        # not count), so the next sample reads a settled factor.
        self.recorder.wait_for(lambda: True if self.recorder.scale and abs(
            self.recorder.scale[-1][1] - value) < 1e-6 else None, ARRIVAL_TIMEOUT_S)

    # -- driver -------------------------------------------------------------------------
    def run_path(self, path: str) -> None:
        print(f"{time.strftime('%H:%M:%S')} path {path}", flush=True)
        if path == "edge_reaction":
            self.edge_path(path, "latency_edge", GRIPPER, both_edges=True)
            self.e6_from_history()
            return
        if path == "motion_reaction":
            self.edge_path(path, "latency_motion", ARM, both_edges=True)
            return
        if path == "chain_first_request":
            self.edge_path(path, "latency_chain", GRIPPER, both_edges=False)
            return
        self.ensure_scenario("latency_stop")
        if path == "stop":
            self.check_long_moves()
        sample = self.stop_sample if path == "stop" else self.scale_sample
        failures = attempts = 0
        while self.wanted(path) and attempts < 3 * (self.args.warmup + self.args.samples):
            attempts += 1
            try:
                sample()
                failures = 0
            except SampleError as error:
                failures += 1
                self.record(path, "setup_failed", error=describe(error))
                if failures >= MAX_CONSECUTIVE_FAILURES:
                    raise


def rig_meta(args: argparse.Namespace, recorder: Recorder) -> dict[str, Any]:
    return {"recorder": recorder.rig, "python": platform.python_version(),
            "kernel": platform.release(), "machine_arch": platform.machine(),
            "cpus": os.cpu_count(), "rig_cpu": args.rig_cpu, "rig_fifo": args.rig_fifo,
            "hog_cpus": args.hog_cpus, "samples_wanted": args.samples, "warmup": args.warmup,
            "rmw": os.environ.get("RMW_IMPLEMENTATION"), "ros_distro": os.environ.get("ROS_DISTRO"),
            "ros_domain_id": os.environ.get("ROS_DOMAIN_ID")}


def results(rig: Rig) -> dict[str, dict[str, Any]]:
    figures = {}
    for path, rows in rig.attempts.items():
        accepted = [r["latency_ns"] for r in rows if r["outcome"] == "accepted"]
        failed = sum(1 for r in rows if r["outcome"] in FAILED)
        if accepted or failed:
            figures[path] = latency_results.figure(accepted, failed)
            figures[path]["outcomes"] = {o: sum(1 for r in rows if r["outcome"] == o)
                                         for o in sorted({r["outcome"] for r in rows})}
    return figures


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--release", required=True, help="label, e.g. 0.3.1 or 0.4.0")
    parser.add_argument("--source-root", type=Path, default=Path("/workspace"))
    parser.add_argument("--headless", default="http://127.0.0.1:9010")
    parser.add_argument("--setup-base", default="http://127.0.0.1:3000")
    parser.add_argument("--recorder", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--paths", default=",".join(PATHS))
    parser.add_argument("--samples", type=int, default=200)
    parser.add_argument("--warmup", type=int, default=5)
    parser.add_argument("--condition", default="unloaded")
    parser.add_argument("--hog-cpus", default="", help="cpu list for the cpu_ordinary condition")
    parser.add_argument("--rig-cpu", type=int, default=None)
    parser.add_argument("--rig-fifo", type=int, default=0)
    parser.add_argument("--machine", default=platform.node())
    parser.add_argument("--commit", default=os.environ.get("MF_SOURCE_COMMIT", "unknown"))
    args = parser.parse_args()
    unknown = set(args.paths.split(",")) - set(PATHS)
    if unknown:
        parser.error(f"unknown paths {sorted(unknown)}")
    args.out.mkdir(parents=True, exist_ok=False)
    if args.rig_cpu is not None:
        os.sched_setaffinity(0, {args.rig_cpu})
    hogs = start_hogs(args.hog_cpus) if args.hog_cpus else []
    recorder = Recorder(args.recorder, args.rig_cpu, args.rig_fifo, args.out / "recorder.log")
    rig = Rig(args, recorder)
    aborted: dict[str, str] = {}
    try:
        if recorder.wait_for(lambda: next((r for r in recorder.rig if r.startswith("ready")), None),
                             30) is None:
            raise RuntimeError("arrival_recorder did not start")
        for path in args.paths.split(","):
            try:
                rig.run_path(path)
            except Exception as error:  # recorded; the other paths continue
                aborted[path] = describe(error)
                print(f"path {path} aborted: {aborted[path]}", flush=True)
                rig.scenario = None
                try:
                    rig.end_run()
                except Exception:
                    rig.run_id = None
        rig.end_run()
    finally:
        for hog in hogs:
            hog.kill()
        meta = {**rig_meta(args, recorder), "aborted_paths": aborted, "notes": rig.notes}
        latency_results.write(args.out / "results.json", suite="tests/latency", release=args.release,
                              machine=args.machine, commit=args.commit, condition=args.condition,
                              figures=results(rig), meta=meta)
        recorder.close()
    print(latency_results.table(latency_results.load(args.out / "results.json")), flush=True)
    return 1 if aborted else 0


if __name__ == "__main__":
    sys.exit(main())
