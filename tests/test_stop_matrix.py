"""The live Stop matrix driver (scripts/soak/stop_matrix): its cell table,
its checks and one pass over a fake workbench.

The fake answers the Composer routes the driver uses with the shapes of the
live API (recorded GETs, Thor ee1dbc49 run 2026-11-29) and a coarse cycle: it
only shows that the driver reaches each moment, sends the Stop, waits out the
transients the product shows (a node `stopping` until its stop is reported,
OD-447; Resume and a failure hold's Continue not yet offered), follows the
recovery and writes its results; it does not stand for the product's Stop
semantics.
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
_spec = importlib.util.spec_from_file_location(
    "stop_matrix", REPOSITORY / "scripts/soak/stop_matrix/stop_matrix.py")
assert _spec and _spec.loader
sm = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = sm
_spec.loader.exec_module(sm)

START = "0123456789abcdef"
# OD-455: the Scenario's instant nodes, by the catalog rule.
INSTANT = sm.instant_nodes()


# ---------------------------------------------------------------- the table

def test_every_cell_names_known_kinds_moments_and_sources() -> None:
    names = [cell.name for cell in sm.CELLS]
    assert len(names) == len(set(names))
    for cell in sm.CELLS:
        assert cell.kind in sm.KINDS
        assert cell.moment in sm.MOMENTS
        assert cell.sources and all(source in sm.SPEC for source in cell.sources)
        assert (cell.group is not None) == (cell.kind == "stop"), cell.name
        for node in [*cell.expect.statuses, *cell.expect.history]:
            assert node in sm.GROUP_OF or node in sm.STATION or node in ("hold_skipped", "clamp_off"), node
    kinds = {cell.kind for cell in sm.CELLS}
    assert kinds == set(sm.KINDS)


def test_select_and_list() -> None:
    assert {c.name for c in sm.select(sm.CELLS, ["halt@*"])} == {
        c.name for c in sm.CELLS if c.kind == "halt"}
    with pytest.raises(SystemExit):
        sm.select(sm.CELLS, ["nothing@here"])
    rows = [json.loads(line) for line in sm.list_cells(sm.CELLS).splitlines()]
    assert len(rows) == len(sm.CELLS) and all(row["sources"] for row in rows)


def test_arguments() -> None:
    args = sm.parse_args(["--list"])
    assert args.scenario_path == sm.DEFAULT_SCENARIO_PATH and args.lane == "mock"
    with pytest.raises(SystemExit):
        sm.parse_args(["--lane", "sim", "--out", "x"])  # a sim Scenario must be named
    with pytest.raises(SystemExit):
        sm.parse_args([])  # --out
    with pytest.raises(SystemExit):
        sm.parse_args(["--out", "x", "--repeat", "0"])
    args = sm.parse_args(["--lane", "real", "--scenario-path", "/p.scenario", "--out", "x", "--cells", "stop*",
                          "--repeat", "3"])
    assert (args.lane, args.scenario_path, args.cells, args.repeat) == ("real", "/p.scenario", ["stop*"], 3)


# ---------------------------------------------------------------- the checks

def _cell(name: str) -> Any:
    return next(cell for cell in sm.CELLS if cell.name == name)


def _seen(state: str, statuses: dict[str, str], groups: dict[str, str], ops: dict[str, str] | None = None) -> Any:
    controls = {"execution_selections": {"hold_revision": 3, "groups": [
        {"group_id": g, "state": s, "resume_allowed": s in ("held", "mixed")} for g, s in groups.items()]}}
    return sm.Seen(0.0, {"state": state, "node_statuses": statuses}, controls, ops or {})


def test_settle_checks_follow_the_expectation() -> None:
    cell = _cell("stop:lite6_arm@joint_move")
    held = _seen("intervention_required", {"move_to_rest": "held"}, {"lite6_arm": "held", "ur5e_arm": "running"},
                 {"move_to_rest": "interrupted", "ur5e_joint_motion": "executing"})
    assert {c.name: c.outcome for c in sm.settle_checks(cell, held)} == {
        "run_state": "pass", "status:move_to_rest": "pass", "no_group_stopping": "pass", "robot_stopped": "pass"}
    # The move completed before the Stop landed: the not-entered run state.
    done = _seen("running", {"move_to_rest": "success"}, {"lite6_arm": "held"})
    assert all(c.outcome == "pass" for c in sm.settle_checks(cell, done))
    moving = _seen("running", {"move_to_rest": "running"}, {"lite6_arm": "stopping"}, {"move_to_rest": "executing"})
    failed = {c.name for c in sm.settle_checks(cell, moving) if c.outcome == "fail"}
    assert failed == {"run_state", "status:move_to_rest", "no_group_stopping", "robot_stopped"}


def test_a_held_pneumatic_command_leaves_the_run_running() -> None:
    """OD-449: a hold of only a pneumatic command leaves the run `running`
    (no Kernel operation, nothing to recover); Stop all may also hold the
    other robot's operation. Its status and History stay checked."""
    assert _cell("stop:lite6_arm@pneumatic_gripper").expect.run_states == frozenset({"running"})
    assert _cell("stop_all@pneumatic_gripper").expect.run_states == frozenset({"running", "intervention_required"})
    for name in ("stop:lite6_arm@pneumatic_gripper", "stop_all@pneumatic_gripper"):
        cell = _cell(name)
        assert not any("pneumatic" in what for what in cell.expect.undefined)
        held = _seen("running", {"close_gripper": "held"}, {"lite6_arm": "held", "ur5e_arm": "running"})
        outcomes = {c.name: c.outcome for c in sm.settle_checks(cell, held)}
        assert outcomes["status:close_gripper"] == "pass" and outcomes["run_state"] == "pass"
        history = {c.name: c.outcome for c in sm.history_checks(cell, {"close_gripper": ("stopped", "succeeded")})}
        assert history["history:close_gripper"] == "pass"
        assert {c.name: c.outcome for c in sm.history_checks(
            cell, {"close_gripper": ("interrupted", "succeeded")})}["history:close_gripper"] == "fail"
    assert _cell("halt@pneumatic_gripper").expect.run_states == frozenset({"halted"})
    assert _cell("stop:ur5e_arm@servo_gripper").expect.run_states == frozenset({"intervention_required"})


def test_history_and_end_checks() -> None:
    cell = _cell("stop:lite6_arm@lite6_entry_held")
    rows = [{"outcome": "succeeded", "attempt": {"node_instance_id": "open_gripper_start", "node_attempt_id": 9}},
            {"outcome": "not_started", "attempt": {"node_instance_id": "open_gripper_start", "node_attempt_id": 6}},
            {"outcome": "succeeded", "attempt": {"node_instance_id": "settle_timer", "node_attempt_id": 5}}]
    attempts = sm.attempts_by_node(rows)
    assert attempts["open_gripper_start"] == ("not_started", "succeeded")
    assert all(c.outcome == "pass" for c in sm.history_checks(cell, attempts))
    # Not entered while held: one attempt after Resume (E12 kNotEnteredCite).
    assert all(c.outcome == "pass" for c in sm.history_checks(cell, sm.attempts_by_node(rows[:1] + rows[2:])))
    assert sm.history_checks(cell, {})[0].outcome == "fail"
    assert sm.end_checks(cell, {"state": "succeeded", "run_end": {"end_reason": "completed"}})[0].outcome == "pass"
    reset = _cell("reset@timer")
    assert sm.end_checks(reset, {"state": "stopped", "run_end": {"end_reason": "stopped"}})[0].outcome == "pass"
    assert [c.outcome for c in sm.undefined_checks(_cell("stop_all@timer"), {})] == ["undefined"]


def test_od448_outcomes() -> None:
    """A hold's attempt is `stopped`, a Program Stop's or Reset's `interrupted`
    (timers included); live ee1dbc49 showed `stopped` under a Reset."""
    def outcomes(name: str, node: str, *seq: str) -> str:
        return next(c.outcome for c in sm.history_checks(_cell(name), {node: seq}) if c.name == f"history:{node}")

    for name, node in (("stop:lite6_arm@joint_move", "move_to_rest"), ("stop_all@cartesian_move",
                       "move_to_pick_approach"), ("halt@ur5e_second_move", "ur5e_joint_motion_2")):
        assert outcomes(name, node, "stopped", "succeeded") == "pass"
        assert outcomes(name, node, "interrupted", "succeeded") == "fail"
    for name, node in (("reset@timer", "settle_timer"), ("reset@ur5e_timer", "ur5e_dwell"),
                       ("reset@wait_input", "wait_part"), ("reset@joint_move", "move_to_rest")):
        assert outcomes(name, node, "interrupted") == "pass"
        assert outcomes(name, node, "stopped") == "fail"


def test_not_started_cause_is_the_code_itself() -> None:
    # Live ee1dbc49 (stop:lite6_arm@pneumatic_gripper): a generic code with the fence as its reason.
    generic = {"outcome": "not_started", "attempt": {"node_instance_id": "attach_graspable", "node_attempt_id": 7},
               "error": {"code": "invalid_state_transition", "details": {"reason": "program_node_stop_fence_active"}}}
    typed = {**generic, "error": {"code": "program_node_stop_fence_active", "details": {"hold_revision": 179}}}
    assert [c.outcome for c in sm.not_started_checks([generic])] == ["fail"]
    assert sm.not_started_checks([generic])[0].observed["details"] == {"reason": "program_node_stop_fence_active"}
    assert [c.outcome for c in sm.not_started_checks([typed])] == ["pass"]


def test_settle_waits_for_stopping_nodes() -> None:
    cell = _cell("stop:lite6_arm@move_dispatch")
    seen = _seen("running", {"move_to_pick_approach": "stopping", "ur5e_joint_motion_2": "running"},
                 {"lite6_arm": "held", "ur5e_arm": "running"})
    assert sm.stopping_nodes(cell, seen) == ["move_to_pick_approach"]
    assert sm.stopping_nodes(_cell("stop:ur5e_arm@ur5e_second_move"), seen) == []


def test_entry_held_moment_on_the_live_shape() -> None:
    """The live moment_missed row (Thor ee1dbc49): the Lite 6 group held from the
    station Timer on, the UR5e branch done, open_gripper_start `idle`."""
    statuses = {n: "idle" for n in sm.LITE6_NODES}
    statuses.update({n: "success" for n in sm.STATION + sm.UR5E_NODES})
    live = _seen("running", statuses, {"all": "mixed", "lite6_arm": "held", "ur5e_arm": "running"})
    assert sm._entry_held(live)
    assert sm._entry_held(_seen("running", {**statuses, "open_gripper_start": "held"}, {"lite6_arm": "held"}))
    # Not yet: the station still runs, or the group is not held.
    assert not sm._entry_held(_seen("running", {**statuses, "settle_timer": "running", "ur5e_open_gripper": "idle"},
                                    {"lite6_arm": "held"}))
    assert not sm._entry_held(_seen("running", statuses, {"lite6_arm": "running"}))


def test_broken_reason() -> None:
    # Live final_cycle status (Thor ee1dbc49): a Reset's scene preparation failed, the run left held.
    live = {"state": "terminal_awaiting_reset", "run": {"state": "intervention_required"},
            "failure": {"code": "program_cycle_reset_scene_preparation_failed"}}
    assert sm.broken_reason(live) == "program_cycle_reset_scene_preparation_failed"
    assert sm.broken_reason({**live, "failure": None}) == "terminal_awaiting_reset with the run intervention_required"
    # A run's own end leaves the cycle terminal, awaiting its Reset: not broken.
    assert sm.broken_reason({"state": "terminal_awaiting_reset", "run": {"state": "succeeded"}, "failure": None}) \
        is None
    assert sm.broken_reason({"state": "idle_after_reset"}) is None


def test_cut_bounds() -> None:
    big = {"x": "y" * 40000}
    assert len(sm.cut(big)) == sm.CUT + 3 and len(sm.cut(big, sm.FULL_CUT)) == sm.FULL_CUT + 3
    assert sm.cut({"x": "y" * 4000}, sm.FULL_CUT) == {"x": "y" * 4000}


def test_summary_table() -> None:
    rows = [{"cell": "a", "verdict": "pass", "checks": [{"name": "undefined:x", "outcome": "undefined"}]},
            {"cell": "a", "verdict": "fail", "checks": [{"name": "run_state", "outcome": "fail"}]},
            {"cell": "b", "verdict": "error", "error": "moment_missed", "checks": []}]
    summary, text = sm.summarize(rows)
    assert summary["a"] == {"runs": 2, "pass": 1, "fail": 1, "error": 0, "failed_checks": ["run_state"],
                            "undefined": ["x"], "errors": []}
    assert summary["b"]["errors"] == ["moment_missed"]
    assert "Recorded, undefined in spec: x" in text


# ---------------------------------------------------------------- a fake workbench

DURATION = {"instant": 1, "timer": 6, "wait": 6, "gripper": 4, "motion": 6}
# Reads a stopped node shows `stopping` (OD-447) and a failure hold's Continue stays disabled.
STOPPING_READS = 3
CONTINUE_DISABLED_READS = 6


def _kind(node: str) -> str:
    if node in sm.MOTIONS:
        return "motion"
    if "gripper" in node:
        return "gripper"
    if node in ("settle_timer", "ur5e_dwell"):
        return "timer"
    return "wait" if node == "wait_part" else "instant"


class FakeRun:
    BRANCHES = (("station", None, sm.STATION), ("lite6", sm.LITE6, sm.LITE6_NODES),
                ("ur5e", sm.UR5E, sm.UR5E_NODES), ("tail", sm.LITE6, ("unreachable_hold", "hold_skipped")),
                ("end", None, ("clamp_off",)))

    def __init__(self, cell: "FakeCell", rn: int):
        self.cell, self.rn = cell, rn
        self.state, self.revision, self.hold_revision = "running", 1, 1
        self.statuses = {n: "idle" for _, _, nodes in self.BRANCHES for n in nodes}
        self.index = {name: 0 for name, _, _ in self.BRANCHES}
        self.left: dict[str, int] = {}
        self.attempt = 0
        self.attempt_of: dict[str, int] = {}
        self.op_of: dict[str, int] = {}
        self.admission: set[str] = set()
        self.groups = {sm.LITE6: "ready", sm.UR5E: "ready"}
        self.offer: dict[str, Any] | None = None
        self.continue_disabled = 0
        self.run_end: dict[str, Any] | None = None
        self.halted = False
        # node -> reads left showing `stopping`.
        self.stopping: dict[str, int] = {}

    def active(self) -> list[tuple[str, str | None, str]]:
        done = lambda name: self.index[name] >= len(dict((b[0], b[2]) for b in self.BRANCHES)[name])  # noqa: E731
        out = []
        for name, group, nodes in self.BRANCHES:
            if name in ("lite6", "ur5e") and not done("station"):
                continue
            if name == "tail" and not (done("lite6") and done("ur5e")):
                continue
            if name == "end" and not done("tail"):
                continue
            if self.index[name] < len(nodes):
                out.append((name, group, nodes[self.index[name]]))
        return out

    def record(self, node: str, outcome: str, error: dict[str, Any] | None = None) -> None:
        # OD-455: an instant node's success or failed check is counted
        # (`program_node_counts`, here one window per attempt), not a row.
        if node in INSTANT and outcome in ("succeeded", "failed"):
            self.cell.event("program_node_counts", self.rn, None, {
                "program_run_id": self.rn, "reason": "period", "part": 1, "parts": 1, "nodes": [
                    {"node_instance_id": node, "succeeded": int(outcome == "succeeded"),
                     "failed": int(outcome == "failed")}]})
            return
        self.cell.event("program_node_attempt_finished", self.rn, None, {
            "outcome": outcome, "error": error, "attempt": {
                "node_instance_id": node, "node_attempt_id": self.attempt_of[node], "program_run_id": self.rn}})

    def enter(self, node: str) -> None:
        self.attempt += 1
        self.attempt_of[node] = self.attempt
        self.statuses[node] = "running"
        self.left[node] = DURATION[_kind(node)]
        if _kind(node) in ("motion", "gripper"):
            op = self.cell.new_operation(self.rn, node)
            self.op_of[node] = op

    def step_stopping(self) -> None:
        """A stopped node shows `stopping` until its stop is reported, then `held`."""
        for node in list(self.stopping):
            self.stopping[node] -= 1
            if self.stopping[node] <= 0:
                del self.stopping[node]
                self.statuses[node] = "held"
                self.cell.ops[self.op_of.pop(node)] = "stopped"
                self.record(node, "stopped")  # OD-448: a hold's attempt

    def tick(self) -> None:
        self.step_stopping()
        if self.state not in ("running", "intervention_required"):
            return
        for name, group, node in self.active():
            status = self.statuses[node]
            if status == "idle":
                if group is not None and self.groups[group] != "running":
                    # A held group's node is not entered (live: it stays `idle`).
                    continue
                self.enter(node)
            elif status == "running":
                self.left[node] -= 1
                if self.left[node] > 0:
                    continue
                if node in self.op_of:
                    self.cell.ops[self.op_of.pop(node)] = "completed"
                if node == "unreachable_hold":
                    self.statuses[node] = "failure"
                    self.record(node, "failed")
                    self.groups[sm.LITE6] = "held"
                    self.state = "intervention_required"
                    self.offer = {"offer_id": "o1", "offer_revision": 1, "node_instance_id": node}
                    self.continue_disabled = CONTINUE_DISABLED_READS
                    continue
                self.statuses[node] = "success"
                self.record(node, "succeeded")
                self.index[name] += 1
        if not self.active():
            self.state, self.run_end = "succeeded", {"end_reason": "completed", "details": {}}

    def stop(self, groups: list[str], halt: bool = False) -> None:
        for group in groups:
            for node in [n for n, g in sm.GROUP_OF.items() if g == group]:
                if self.statuses[node] == "running" and _kind(node) in ("motion", "gripper"):
                    self.statuses[node] = "stopping"
                    self.cell.ops[self.op_of[node]] = "stopping"
                    self.stopping[node] = STOPPING_READS
            self.groups[group] = "held"
        if self.offer is not None:  # the newer Stop's containment is confirmed first
            self.continue_disabled = CONTINUE_DISABLED_READS
        self.hold_revision += 1
        self.halted = self.halted or halt
        self.state = "halted" if halt else "intervention_required"

    def resume_reason(self, group: str) -> str | None:
        """Why the group's Resume is not offered (live reason codes)."""
        if self.groups[group] != "held":
            return "program_selection_not_held"
        if self.halted:
            return "program_halt_active"
        if any(sm.GROUP_OF.get(n) == group for n in self.stopping):
            return "selected_motion_is_stopping"
        if self.offer is not None and group == sm.LITE6:
            return "program_selection_recovery_required"
        return None

    def resume(self, groups: list[str]) -> None:
        for group in groups:
            self.groups[group] = "running"
            for node in [n for n, g in sm.GROUP_OF.items() if g == group and self.statuses[n] == "held"]:
                if node in self.admission:
                    self.record(node, "not_started", {"code": "program_node_stop_fence_active"})
                    self.admission.discard(node)
                self.statuses[node] = "idle"
        self.hold_revision += 1
        self.state = "running"

    def end(self) -> None:
        self.stopping.clear()
        for node, status in self.statuses.items():
            if status in ("running", "stopping"):
                self.statuses[node] = "interrupted"
                if node in self.op_of:
                    self.cell.ops[self.op_of.pop(node)] = "interrupted"
                self.record(node, "interrupted")
            elif node in self.admission:
                self.statuses[node] = "idle"
                self.record(node, "not_started", {"code": "program_node_stop_fence_active"})
        self.state, self.run_end = "stopped", {"end_reason": "stopped", "details": {"stopped_by": "operator"}}

    def read(self) -> dict[str, Any]:
        self.tick()
        return {"state": self.state, "run_revision": self.revision, "node_statuses": dict(self.statuses),
                "run_end": self.run_end, "reason_code": None}

    def controls(self) -> dict[str, Any]:
        self.step_stopping()
        groups = [{"group_id": g, "state": s, "start_allowed": s == "ready",
                   "resume_allowed": s == "held" and self.resume_reason(g) is None,
                   "resume_unavailable_reason": self.resume_reason(g) if s == "held" else None}
                  for g, s in self.groups.items()]
        offers = []
        if self.offer:
            enabled = self.continue_disabled <= 0
            self.continue_disabled -= 1
            offers = [{"offer": {**self.offer, "actions": [
                {"action_id": "continue_with_failure", "requires_confirmation": False,
                 "performs_backend_reset": False, "enabled": enabled,
                 "disabled_reason_code": None if enabled else "failure_pause_containment_unconfirmed"}]}}]
        return {"execution_selections": {"hold_revision": self.hold_revision, "groups": groups},
                "recovery_offers": offers, "recovery_offer": None}


class FakeCell:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.runs: dict[int, FakeRun] = {}
        self.run: FakeRun | None = None
        self.events: list[dict[str, Any]] = []
        self.ops: dict[int, str] = {}
        self.ended_rows: list[dict[str, Any]] = []
        self.posts: list[str] = []
        self.refusals: list[tuple[str, str]] = []
        # Fail the Reset that ends this run (a broken cell state).
        self.fail_reset_of_run: int | None = None
        self.failure: dict[str, Any] | None = None

    def event(self, kind: str, rn: int | None, op: int | None, payload: dict[str, Any]) -> None:
        self.events.append({"sequence": len(self.events) + 1, "application_start_id": START,
                            "event": {"event_type": kind, "program_run_id": None if rn is None else str(rn),
                                      "operation_id": op, "message": kind}, "payload": payload})

    def new_operation(self, rn: int, node: str) -> int:
        op = len(self.ops) + 1
        self.ops[op] = "executing"
        self.event("operation_accepted", rn, op, {"journal_payload": {"intent": {"participants": [
            {"action_span": {"node_instance_id": node, "program_run_id": rn}}]}}})
        return op

    def row(self, body: dict[str, Any], kind: str, refused: str | None = None) -> dict[str, Any]:
        end = {"outcome": "succeeded", "error": None}
        if refused is not None:
            self.refusals.append((kind, refused))
            end = {"outcome": "refused", "error": {"code": "invalid_state_transition", "details": {"reason": refused}, "producer": "program_runner"}}
        row = {"request_key": body["request_key"], "kind": kind, "end": end}
        self.ended_rows.insert(0, row)
        return {"command": {"request_key": body["request_key"], "kind": kind}}

    def cycle(self) -> dict[str, Any]:
        active = self.run is not None
        if self.failure is not None:
            return {"state": "terminal_awaiting_reset", "program_run_id": self.run.rn, "cycle_generation": 1,
                    "cycle_claim_generation": 1, "terminal_or_settlement_reference": None, "failure": self.failure,
                    "run": {"state": self.run.state}, "allowed_commands": [],
                    "runner_commands": {"in_progress": None, "ended": self.ended_rows[:16]}}
        return {"state": "running" if active else "idle_after_reset",
                "program_run_id": self.run.rn if active else None, "cycle_generation": 1,
                "cycle_claim_generation": 1, "terminal_or_settlement_reference": None,
                "allowed_commands": [{"command_kind": "program_resume_halt",
                                      "allowed": bool(active and self.run.state == "halted")}],
                "runner_commands": {"in_progress": None, "ended": self.ended_rows[:16]}}

    def get(self, url: str) -> tuple[int, Any]:
        parsed = urlparse(url)
        path, query = parsed.path, parse_qs(parsed.query)
        parts = path.strip("/").split("/")
        if path == "/api/runtime":
            return 200, {"application_start_id": START}
        if path == "/api/cycle/status":
            return 200, self.cycle()
        if path == "/api/program/readiness":
            return 200, {"can_execute": self.run is None}
        if path == "/api/program/applied":
            return 200, {"scenario_id": sm.SCENARIO, "source_document_digest": "sha256:" + "1" * 64,
                         "source": {"record_digest": "sha256:" + "2" * 64}}
        if path == "/api/program/workspace":
            return 200, {"draft": {"programRevision": "sha256:" + "3" * 64}}
        if parts[:3] == ["api", "program", "runs"] and len(parts) >= 4:
            assert query.get("application_start_id") == [START]
            run = self.runs[int(parts[3])]
            if len(parts) == 4:
                return 200, run.read()
            if run is not self.run:
                return 404, {"detail": {"code": "program_run_not_found"}}
            return 200, run.controls()
        if path == "/api/execution/history":
            rows = [e for e in reversed(self.events)
                    if (not query.get("program_run_id") or e["event"]["program_run_id"] == query["program_run_id"][0])
                    and (not query.get("event_types") or e["event"]["event_type"] in query["event_types"])]
            before = int(query["before_sequence"][0]) if "before_sequence" in query else None
            rows = [e for e in rows if before is None or e["sequence"] < before][:int(query["limit"][0])]
            more = len(rows) == int(query["limit"][0])
            return 200, {"events": [{k: v for k, v in e.items() if k != "payload"} for e in rows],
                         "next_before_sequence": rows[-1]["sequence"] if rows and more else None}
        if parts[:3] == ["api", "execution", "history"] and len(parts) == 4:
            event = self.events[int(parts[3]) - 1]
            return 200, {"event": {**event["event"], "payload": event["payload"]}}
        if parts[:3] == ["api", "execution", "operations"]:
            return 200, {"operation": {"state": self.ops[int(parts[3])]}}
        return 404, {"detail": {"code": "not_found", "path": path}}

    def post(self, path: str, body: dict[str, Any]) -> tuple[int, Any]:
        self.posts.append(path)
        parts = path.strip("/").split("/")
        if path == "/api/program/runs":
            rn = len(self.runs) + 1
            self.run = self.runs[rn] = FakeRun(self, rn)
            return 200, self.row(body, "start")
        if path == "/api/execution/stop-all":
            if self.run:
                self.run.stop([sm.LITE6, sm.UR5E])
            self.event("stop_event_accepted", None, None, {"journal_payload": {"event_id": 1}})
            return 200, {"ok": True}
        if path == "/api/execution/halt":
            if self.run:
                self.run.stop([sm.LITE6, sm.UR5E], halt=True)
            return 200, {"ok": True}
        if path == "/api/program/cycle/reset":
            if self.run is not None and self.run.rn == self.fail_reset_of_run:
                self.failure = {"code": "program_cycle_reset_scene_preparation_failed", "producer": None,
                                "details": {"cause_code": "scene_object_state_conflict"}}
                end = {"outcome": "failed", "error": {"code": self.failure["code"], "details": self.failure["details"], "producer": "program_runner"}}
                self.ended_rows.insert(0, {"request_key": body["request_key"], "kind": "reset", "end": end})
                return 200, {"command": {"request_key": body["request_key"], "kind": "reset"}}
            if self.run is not None:
                self.run.end()
            self.run = None
            return 200, self.row(body, "reset")
        if path == "/api/cycle/recovery-actions":
            run = self.run
            if run.continue_disabled > 0:
                return 200, self.row(body, "recovery_action", "failure_pause_containment_unconfirmed")
            run.offer = None
            run.index["tail"] += 1
            run.resume([sm.LITE6])
            return 200, self.row(body, "recovery_action")
        run = self.runs[int(parts[3])]
        assert body["application_start_id"] == START and len(body["request_key"]) == 32
        if parts[4] == "motion-start":
            for group in body["group_ids"]:
                run.groups[group] = "running"
            return 200, self.row(body, "start_motion")
        if parts[4] == "motion-stop":
            run.stop(body["group_ids"])
            return 200, {"ok": True}
        if parts[4] == "resume-motion":
            reasons = [r for r in map(run.resume_reason, body["group_ids"]) if r is not None]
            if reasons:
                return 200, self.row(body, "resume_motion", reasons[0])
            run.resume(body["group_ids"])
            return 200, self.row(body, "resume_motion")
        if parts[4] == "resume-halt":
            run.halted = False
            run.state = "intervention_required"
            return 200, self.row(body, "resume_halt")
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


def test_one_pass_over_a_fake_workbench(fake: Any, tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(sm, "POLL_S", 0.0)
    cells = ["halt@idle", "stop:lite6_arm@joint_move", "stop:lite6_arm@both_first_moves",
             "stop:lite6_arm@lite6_entry_held", "reset@timer", "reset@lite6_entry_held", "stop_all@failure_hold",
             "halt@failure_hold", "stop:lite6_arm@failure_hold", "reset@failure_hold", "stop_all@pneumatic_gripper",
             "halt@ur5e_second_move", "reset@ur5e_timer"]
    assert sm.main(["--base-url", fake.url, "--out", str(tmp_path), "--no-load", "--machine", "fake",
                    "--commit", "abc123", "--cells", *cells]) == 0
    rows = [json.loads(line) for line in (tmp_path / "results.jsonl").read_text().splitlines()]
    # Table order, then the closing undisturbed cycle.
    assert [row["cell"] for row in rows] == [c.name for c in sm.select(sm.CELLS, cells)] + ["final_cycle"]
    assert sorted(row["cell"] for row in rows[:-1]) == sorted(cells)
    assert all(row["machine"] == "fake" and row["commit"] == "abc123" and row["lane"] == "mock" for row in rows)
    by_cell = {row["cell"]: row for row in rows}
    for name in cells:
        assert by_cell[name]["error"] is None, (name, by_cell[name]["evidence"])
    checks = {name: {c["name"]: c["outcome"] for c in by_cell[name]["checks"]} for name in cells}
    assert checks["stop:lite6_arm@joint_move"]["history:move_to_rest"] == "pass"
    assert by_cell["stop:lite6_arm@joint_move"]["evidence"]["history"]["move_to_rest"] == ["stopped", "succeeded"]
    # The Stop settled past `stopping` (OD-447) before the status check.
    assert checks["stop:lite6_arm@joint_move"]["status:move_to_rest"] == "pass"
    assert checks["stop:lite6_arm@both_first_moves"]["peer_finishes"] == "pass"
    assert checks["stop:lite6_arm@lite6_entry_held"]["history:open_gripper_start"] == "pass"
    assert checks["stop:lite6_arm@lite6_entry_held"]["status:open_gripper_start"] == "pass"
    assert checks["reset@lite6_entry_held"]["history:open_gripper_start"] == "pass"
    assert checks["reset@timer"]["run_end"] == "pass"
    assert by_cell["reset@ur5e_timer"]["evidence"]["history"]["ur5e_dwell"] == ["interrupted"]
    # Continue only once enabled, Resume only once offered (never refused).
    assert fake.refusals == []
    assert by_cell["halt@failure_hold"]["evidence"]["recovery"][:2] == ["execute", "continue:unreachable_hold"]
    assert checks["stop_all@failure_hold"]["history:unreachable_hold"] == "pass"
    assert checks["stop_all@failure_hold"]["undefined:whether the failure hold's offer stays under the Stop"] \
        == "undefined"
    assert all(row["verdict"] == "pass" for row in rows), [(r["cell"], r["verdict"], [
        c for c in r["checks"] if c["outcome"] == "fail"]) for r in rows if r["verdict"] != "pass"]
    summary = json.loads((tmp_path / "summary.json").read_text())
    assert summary["machine"] == "fake" and summary["commit"] == "abc123"
    assert "stop:lite6_arm@joint_move" in (tmp_path / "summary.txt").read_text()


def test_resume_never_offered_is_recorded(fake: Any, tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(sm, "POLL_S", 0.0)
    monkeypatch.setattr(FakeRun, "resume_reason", lambda self, group: "program_selection_recovery_required")
    assert sm.main(["--base-url", fake.url, "--out", str(tmp_path), "--no-load", "--machine", "fake",
                    "--commit", "abc123", "--cells", "stop:lite6_arm@joint_move"]) == 0
    row = json.loads((tmp_path / "results.jsonl").read_text().splitlines()[0])
    assert row["verdict"] == "error" and row["error"] == "resume_unavailable"
    info = row["evidence"]["info"]
    assert info["disabled_reason_code"]["lite6_arm"] == "program_selection_recovery_required"
    # The checks before the failing step stay in the row's evidence.
    assert row["evidence"]["after_stop"]["statuses"]["move_to_rest"] == "held"
    assert fake.refusals == []


def test_a_failed_reset_stops_the_run(fake: Any, tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(sm, "POLL_S", 0.0)
    fake.fail_reset_of_run = 2  # run 1 is the baseline; run 2 the first cell's
    assert sm.main(["--base-url", fake.url, "--out", str(tmp_path), "--no-load", "--machine", "fake",
                    "--commit", "abc123", "--cells", "reset@timer", "reset@ur5e_timer"]) == 2
    rows = [json.loads(line) for line in (tmp_path / "results.jsonl").read_text().splitlines()]
    assert [row["cell"] for row in rows] == ["reset@timer"]  # no further cell, no final cycle
    assert rows[0]["error"] == "broken_cell_state" and rows[0]["evidence"]["step"] == "reset_failed"
    assert rows[0]["evidence"]["info"]["cycle"]["failure"]["code"] == "program_cycle_reset_scene_preparation_failed"
    text = (tmp_path / "summary.txt").read_text()
    assert "RUN STOPPED: broken cell state at reset@timer" in text


def test_operation_states_read_only_the_observed_runs_operations(fake: Any, monkeypatch: pytest.MonkeyPatch) -> None:
    """A node's latest operation is its latest in the run observed: an earlier
    run's (live Orin merge-1129: `ur5e_joint_motion_2: stopped` before the
    run reached it) is never reported for it."""
    monkeypatch.setattr(sm.soak, "BASE", fake.url)
    wb = sm.Workbench(sm.DEFAULT_SCENARIO_PATH)
    earlier = fake.new_operation(1, "ur5e_joint_motion_2")
    fake.ops[earlier] = "stopped"
    assert wb.operation_states(1, ["ur5e_joint_motion_2"]) == {"ur5e_joint_motion_2": "stopped"}
    assert wb.operation_states(2, ["ur5e_joint_motion_2"]) == {}
    fake.new_operation(2, "ur5e_joint_motion_2")
    assert wb.operation_states(2, ["ur5e_joint_motion_2"]) == {"ur5e_joint_motion_2": "executing"}


# ---------------------------------------------------------------- OD-455
# A successful attempt of an instant node (catalog `orchestration.clock`, or
# `orchestration.blackboard` without an awaited result), and its failed
# check, is counted in the run's `program_node_counts` rows, not given a
# `program_node_attempt_finished` row; its other outcomes keep their rows.

def _counts(**nodes: tuple[int, int]) -> dict[str, dict[str, int]]:
    return {node: {"succeeded": ok, "failed": bad} for node, (ok, bad) in nodes.items()}


def test_the_instant_nodes_follow_the_catalog_rule_over_the_shipped_catalog() -> None:
    instant = sm.instant_nodes()
    # The Timers and the value writes of the Scenario's Program; never a motion,
    # a gripper command, an I/O node or a wait.
    assert {"settle_timer", "ur5e_dwell", "hold_skipped"} <= instant
    kinds = sm.program_kinds(sm.PROGRAM_PATH)
    assert {kinds[node] for node in instant} <= {"timer", "logic.set_value", "logic.check_condition",
                                                 "logic.check_value"}
    for node in ("wait_part", "check_part", "clamp_off", "move_to_rest", "ur5e_joint_motion", "close_gripper"):
        assert node not in instant, node


def test_the_rule_is_the_engines() -> None:
    assert sm.counted_in_history("orchestration.clock", True)
    assert sm.counted_in_history("orchestration.blackboard", False)
    assert not sm.counted_in_history("orchestration.blackboard", True)  # a wait for a value
    assert not sm.counted_in_history("kernel.operation", False)
    execution = sm.catalog_execution(sm.CATALOG_PATH)
    assert sorted(kind for kind, facts in execution.items() if sm.counted_in_history(*facts)) == [
        "logic.check_condition", "logic.check_value", "logic.set_value", "timer"]


def test_counts_add_up_over_windows_and_parts() -> None:
    records = [
        {"part": 1, "parts": 2, "nodes": [{"node_instance_id": "a", "succeeded": 3, "failed": 0}]},
        {"part": 2, "parts": 2, "nodes": [{"node_instance_id": "b", "succeeded": 1, "failed": 1}]},
        {"part": 1, "parts": 1, "nodes": [{"node_instance_id": "a", "succeeded": 2, "failed": 1}]},
    ]
    assert sm.counts_by_node(records) == _counts(a=(5, 1), b=(1, 1))


def test_an_instant_nodes_success_is_checked_against_the_runs_counts() -> None:
    # The Orin run (stopmatrix-orin-r8): `history:settle_timer expected
    # [['succeeded']] observed []` once the Timer was counted, not a row.
    cell = _cell("stop_all@timer")
    instant = sm.instant_nodes()
    [passed] = sm.history_checks(cell, {}, _counts(settle_timer=(1, 0)), instant)
    assert passed.outcome == "pass", passed
    assert passed.expected == [{"rows": [], "counted": {"succeeded": 1, "failed": 0}}]
    assert "OD-455" in passed.source and "`program_node_counts`" in passed.source
    [missing] = sm.history_checks(cell, {}, {}, instant)
    assert missing.outcome == "fail"
    # A per-attempt row of a success is not what OD-455 records.
    [as_row] = sm.history_checks(cell, {"settle_timer": ("succeeded",)}, {}, instant)
    assert as_row.outcome == "fail"
    for name in ("halt@ur5e_timer", "stop_all@failure_hold"):
        cell = _cell(name)
        node = "ur5e_dwell" if "ur5e" in name else "hold_skipped"
        checks = {c.name: c for c in sm.history_checks(
            cell, {"unreachable_hold": ("failed",)}, _counts(**{node: (1, 0)}), instant)}
        assert all(c.outcome == "pass" for c in checks.values()), checks


def test_an_instant_nodes_other_outcomes_keep_their_rows() -> None:
    cell = _cell("reset@timer")  # the Reset interrupts the running Timer
    instant = sm.instant_nodes()
    [check] = sm.history_checks(cell, {"settle_timer": ("interrupted",)}, {}, instant)
    assert check.outcome == "pass", check
    assert check.expected == [{"rows": ["interrupted"], "counted": {"succeeded": 0, "failed": 0}}]
    [missing] = sm.history_checks(cell, {}, {}, instant)
    assert missing.outcome == "fail"


def test_a_failed_check_of_an_instant_node_is_counted_under_failed() -> None:
    expect = sm.Expect(history={"check_ready": sm._seqs(("failed",))})
    cell = sm.Cell("stop_all", "check", None, expect, ())
    instant = frozenset({"check_ready"})
    [counted] = sm.history_checks(cell, {}, _counts(check_ready=(0, 1)), instant)
    assert counted.outcome == "pass", counted
    [as_row] = sm.history_checks(cell, {"check_ready": ("failed",)}, {}, instant)
    assert as_row.outcome == "fail"


def test_other_nodes_keep_their_per_attempt_rows() -> None:
    cell = _cell("stop_all@joint_move")
    [check] = sm.history_checks(cell, {"move_to_rest": ("stopped", "succeeded")},
                                    _counts(move_to_rest=(9, 0)), sm.instant_nodes())
    assert check.outcome == "pass"
    assert check.expected == [("stopped", "succeeded"), ("succeeded",)]
    assert "OD-455" not in check.source
